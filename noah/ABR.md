# Sunshine-NOAH adaptive bitrate and FEC (ABR)

Owner: ABR agent. Branch `noah/abr`. Read with [GOALS.md](GOALS.md) and [COORDINATION.md](COORDINATION.md).

Status (2026-11-28):
- Implemented and unit-tested on Linux (55 ABR tests, plus the full upstream suite).
- Simulated against models of the GOALS profiles (numbers below).
- Not yet measured on a real stream. BENCH and the lead do that.

## 1. What feedback Sunshine can get

Sources:
- moonlight-common-c at `f900dd47`, the commit moonlight-qt `v6.2.0` pins (`moonlight-common-c/moonlight-common-c`).
- Sunshine `v2026.914.233613`, whose own submodule is two commits older (`62e06638`). The difference does not
  touch feedback.

Moonlight sees Sunshine as a "Sunshine" host because Sunshine reports `appversion` `7.1.431.-1`.
`IS_SUNSHINE()` is `AppVersionQuad[3] < 0`. The control stream is ENet over UDP. With current clients it is
encrypted (`controlProtocolType` 13, `SS_ENC_CONTROL_V2`). Sunshine decrypts the message and re-dispatches the
inner `type` and payload to the same handlers. An unencrypted ENet message is `u16 type` (LE) followed by the
payload.

| Message | Type | Direction | When | Format | Upstream Sunshine |
| --- | --- | --- | --- | --- | --- |
| Periodic ping | `0x0200` | client to host | every 100 ms (`PERIODIC_PING_INTERVAL_MS`), ENet **reliable** | `u16 4, u32 0` | logs at verbose |
| Loss stats | `0x0201` | client to host | **never sent to Sunshine**: only when `!usePeriodicPing` (GFE older than 7.1.415). Sunshine reports 7.1.431 | 32 B LE: `u32 0, u32 50, u32 1000, u64 lastGoodFrame, u32 0, u32 0, u32 0x14`. The "loss count" is always 0 | logs at verbose |
| Frame FEC status `SS_FRAME_FEC_STATUS` | `0x5502` | client to host. The same value is "Set RGB LED" host to client | per FEC block that **needed recovery or was dropped** | 21 B packed, **big-endian**, see below | unknown type, debug log |
| IDR request | `0x0302` | client to host | decoder needs an IDR, RFI unsupported, or the RFI queue overflowed. ENet reliable, urgent channel | `u8[2]` zero | raises IDR |
| RFI `SS_RFI_REQUEST` | `0x0301` | client to host | frames lost or certainly unrecoverable, including "speculative RFI" before the frame completes. ENet reliable, urgent | 24 B LE: `u32 first, u32 reserved, u32 last, u32 reserved[3]` | read as two `int64`, raises RFI |
| LTR ACK `SS_LTR_FRAME_ACK` | `0x0350` | client to host | only for frames marked LTR. Sunshine never marks LTR | `u32 frame, u32 0` | unhandled |

### FEC status in detail

`SS_FRAME_FEC_STATUS` (`Video.h`, filled by `reportFinalFrameFecStatus()` in `RtpVideoQueue.c`):

```
u32 frameIndex                          (big-endian, like every field)
u16 highestReceivedSequenceNumber
u16 nextContiguousSequenceNumber
u16 missingPacketsBeforeHighestReceived (gaps below the highest RTP sequence received)
u16 totalDataPackets
u16 totalParityPackets
u16 receivedDataPackets
u16 receivedParityPackets
u8  fecPercentage                       (from the packet's fecInfo, i.e. what Sunshine actually used)
u8  multiFecBlockIndex
u8  multiFecBlockCount
```

- **Unconditional for Sunshine hosts.** `connectionSendFrameFecStatus()` returns early only if
  `!IS_SUNSHINE()`. The client always advertises `ML_FF_FEC_STATUS | ML_FF_SESSION_ID_V1` in the SDP
  `x-ml-general.featureFlags` to Sunshine hosts. The server does not have to advertise anything.
- **Only lossy blocks are reported.** Messages are generated (a) after a Reed-Solomon recovery that had to
  rebuild data shards, and (b) when a block is abandoned because the next block or frame started arriving
  (unrecoverable). A clean link sends nothing, and a frame that lost every packet sends nothing (it shows up
  as an RFI or IDR request instead).
- **Delivery.** Messages go into a bounded queue (dropped when it is full). The `LossStats` thread flushes
  the queue every 100 ms before its periodic ping, sending each message `ENET_PACKET_FLAG_UNSEQUENCED`
  (unreliable). Reports therefore arrive 0-100 ms plus one-way delay after the loss, in bursts, and may be lost
  themselves.
- **Counting lost packets.** For an unrecoverable block every missing shard is lost
  (`total - received`), because the report is sent only after later data arrived. A recovered block is
  reported as soon as recovery succeeds, while trailing parity may still be in flight, so only
  `missingPacketsBeforeHighestReceived` is counted. See `abr::frame_fec_status_t::lost_packets()`.

### RTT on the control stream

- ENet keeps `roundTripTime` (smoothed, gain 1/8, rounded up) and `roundTripTimeVariance` (gain 1/4) per
  peer. It updates them only when **this side's reliable commands are acknowledged**.
- The client's 100 ms reliable pings refresh the **client's** RTT, not the host's.
- ENet's own keep-alive ping (`ENET_PEER_PING_INTERVAL` 500 ms) fires only when nothing was *received* for
  500 ms. That never happens, because the client pings every 100 ms.
- Upstream Sunshine sends reliable data only for HDR mode, rumble, LEDs and termination. **The host-side
  RTT in upstream is therefore stale for most of a session.**
- The fork calls `enet_peer_ping()` on every controller tick (every 100 ms; a few bytes). That gives roughly
  one acknowledgement between ticks. `abr::rtt_sample_estimator_t` recovers the raw sample from the change of
  the smoothed value and the variance, which removes ENet's ~0.8 s smoothing lag:
  - One acknowledgement with `d = |sample − srtt|` does `rttvar −= ceil(rttvar/4)`, `rttvar += ceil(d/4)`, and
    moves `srtt` by `ceil(d/8)` (`enet_protocol_handle_acknowledge()`). When both changes fit one update, `d` is
    known to within 4 ms, and the estimate is within 2 ms of the real sample.
  - **Several acknowledgements in one tick** fit no single update. This happens when a queue drains and the
    delayed acknowledgements arrive together, and in jitter or return-path stalls. Scaling their combined
    change by 8 overshoots: downwards to an impossible RTT (the S4 smoke run read 130 → 113 ms as a 1 ms sample,
    which became the 30 s base) or upwards to false congestion (27 → 55 ms read as 247 ms). The estimator then
    returns the smoothed RTT instead. It always lies between the smallest and largest real samples, so it can
    neither undercut the path minimum nor exceed the worst sample. The next single-update tick is exact again.
    In the S4 CSV, 797 tick pairs fit one update, 71 had none and 31 had several (all at the congestion onset and
    the drain).
  - Rarely (about 1% of multi-acknowledgement ticks in simulation), several updates happen to look like one and
    the estimate is off. The controller's base guard (section 2) catches the cases that would matter most.
  - ENet's acknowledgement count is not a usable signal: duplicate acknowledgements (after a retransmission)
    also update the RTT, and other reliable traffic shares the peer, so list sizes do not count RTT updates.
- **Windows ENet clock (fixed by a build patch).** At this pin ENet's `enet_time_get()` on Windows was
  `GetTickCount()` (`enet/win32.c`), which advances in ~15.6 ms system ticks whatever timer resolution the process
  requests. A ~32 ms path read as 15.6, 31.3 or 46.9 ms. The 30 s minimum then sat one quantum below the typical
  sample, an idle path showed `q` ≈ 16 ms (above the 15 ms clean limit), and in the S4 smoke run no increase was
  possible (`noah/bench/results/rttfix-20261128.md`). The fork's Windows build now compiles `win32.c` from a copy
  patched with `noah/patches/enet-win32-qpc-clock.patch`: `QueryPerformanceCounter()` milliseconds, still a
  wrapping `enet_uint32` with the same base (`enet_time_set()`). The submodule stays pristine; see
  `noah/patches/README.md`. Linux is unchanged (`unix.c` already has a millisecond clock).
  - **This is a fork-wide change, not part of `abr_enabled`.** It affects every Windows build of the fork,
    including one run with ABR disabled, because ENet's timers (retransmission, timeouts, waits) all use this
    clock. CMake option `SUNSHINE_NOAH_ENET_QPC` (default `ON`) controls it; `-DSUNSHINE_NOAH_ENET_QPC=OFF` builds
    ENet exactly as upstream. The benchmark baseline arm is the upstream tag, so it is unaffected either way.
- **Other ENet timing on Windows with the millisecond clock.** All of it now behaves as ENet already does on Linux
  and on the clients:
  - Every duration ENet measures (time since send, timeouts, `enet_host_service()` waits) used to jump in 15.6 ms
    steps, so it fired up to one tick early or late. It is now accurate to 1 ms.
  - Retransmission timeout `srtt + min(srtt, 4·rttvar)`: the quantization inflated `rttvar` (samples jumped by
    15.6 ms), so the timeout is now tighter, close to `srtt + 4·rttvar` of the real jitter. A reliable command is
    resent when its acknowledgement is later than that. Retransmissions of the host's tiny control packets cost
    one duplicate datagram each and do not affect the controller (duplicate acknowledgements are already handled
    by the estimator).
  - The disconnect limits (`timeoutMinimum` 5 s, `timeoutMaximum` 30 s, 32 attempts), the 500 ms keep-alive ping
    and the 5 s throttle epoch are durations in milliseconds, so they are unchanged.
  - Packet throttle (`rtt > lastRoundTripTime + 2·variance` throttles down): finer, since the variance is no
    longer inflated. The host sends only reliable control messages, and the throttled reliable window always
    allows at least one MTU in flight, so this cannot hold back a control message.
  - Cost: `QueryPerformanceCounter()` is tens of nanoseconds, called a few times per `enet_host_service()`.
  - Measured: `noah/bench/results/enetclock-20261128.md`. On S4 the idle RTT samples are continuous (p5 28, p50 31,
    p95 34 ms on a ~32 ms path) instead of stepped, the base RTT is 25-27 ms, the wire budget is back at ≥ 90%
    of `W_max` 4.35 s after capacity returns, and the stream behaves as before (no timeouts, same CPU).
- The RTT includes the client's ACK scheduling (its control receive thread). This adds a few ms of noise but
  does not bias the queueing-delay signal, which is relative to the minimum.

### What is not available

There is no receive rate, no per-packet arrival time and no client-side jitter. Moonlight's overlay statistics
stay on the client. Delivered rate is therefore inferred as `sent * (1 - loss)`, and capacity from the queue
growth rate (section 2).

## 2. Controller design

The code is `src/abr/abr_controller.{h,cpp}`. It is pure C++ with no Sunshine dependencies: time and feedback
come in as `abr::tick_input_t`, and `abr::decision_t` comes out. It ticks every 100 ms on the control thread.

### Budgets and bounds

- `B_max` is the encoder bitrate **upstream would use** for this session (`config.monitor.bitrate`, after
  Sunshine's FEC, audio and overhead deductions). For 20 Mbps, 20% FEC and stereo that is **14 988 kbps**.
- The **wire budget** `W` is video plus FEC. Its ceiling is `W_max = B_max * (100 + fec_percentage) / 100`,
  the most upstream itself puts on the wire.
- The encoder gets `B = clamp(floor(W * 100 / (100 + F)), abr_min_kbps, B_max)`. FEC overhead is always
  taken from the video share, so `B * (1 + F/100) <= W <= W_max`. The bitrate never exceeds the client's
  request or upstream's choice, and with `F = fec_percentage` on a clean link `B = B_max` exactly (P0 parity).
- Lowering FEC below `fec_percentage` does **not** raise `B` above `B_max`. It only reduces wire usage.

### Signals per tick

| Signal | Definition |
| --- | --- |
| Loss ratio `L` | `lost / sent` over a 500 ms window (lost from FEC status, sent counted by the video thread) |
| Lossy ticks | ticks in that window whose own ratio is ≥ 3% (separates sustained loss from a burst) |
| Queueing delay `q` | min(raw RTT, last 200 ms) − min(raw RTT, last 30 s). The short minimum rejects Wi-Fi spikes (e.g. AWDL); bufferbloat raises every sample. A sample below half the current 30 s minimum is implausible (the path RTT does not halve) and is replaced by the smoothed RTT before it enters either window, so neither minimum can latch onto a bad reconstruction |
| Delay gradient `g` | change of `q` over 300 ms, in ms per ms |
| Capacity estimate | `C = sent_rate / (1 + g)` when `g ≥ 0.05` (a queue growing at `g` drains at `S/(1+g)`) |
| Loss envelope | max(random L) decaying with an 8 s half-life (FEC sizing). Random L is `L` without the ticks whose loss is attributed to congestion (see Adaptive FEC) |

### AIMD with hysteresis

The controller ignores everything during a 2 s warm-up.

**Congestion (decrease).** Any of the following conditions:
- `q ≥ 30 ms` held for 200 ms (`delay`), or `q ≥ 100 ms` immediately (`delay_heavy`). This is the
  delay-gradient path. It fires before the queue overflows.
- `L ≥ 3%` with ≥3 lossy ticks and `q ≥ 15 ms` (`loss_with_delay`): congestion loss.
- `L ≥ 10%` with ≥4 lossy ticks and no queueing, **only once FEC is already at `abr_fec_max`** (`loss_only`).
  This most likely is Wi-Fi loss rather than congestion. The cut is a gentle ×0.9, and after two loss-only cuts
  that did not reduce loss, further loss-only cuts stop until the link has been clean for 1 s.
- `L ≥ 40%` with ≥3 lossy ticks (`loss_severe`): immediate.

**Decrease size.** The new budget is the smallest of:
- `W × 0.85` for delay, or `W × 0.7` for heavy delay.
- `W × (1 − 1.5L)`, bounded to [0.5, 0.85].
- `0.9 × sent × (1 − L)` when loss comes with queueing (below the delivered rate).
- `0.75 × C` when a capacity estimate exists (drains the queue in one step).

The result is never below `W × 0.5` or the floor.

**Hold.**
- Decreases are at least max(500 ms, srtt + 200 ms) apart.
- For 2 s after a decrease, another decrease needs a signal that is *not improving* (the queue and loss have
  not fallen below 80% of their values at the last cut). This stops repeated cuts on stale feedback while the
  queue drains.

**Increase.**
- Only on clean ticks (`L < 2%`, `q < 15 ms`, no congestion), starting 1 s after the last dirty tick, and at
  most every 500 ms.
- The step accelerates: 7.5% of `W_max`, then ×1.5 per consecutive step, up to 15%.
- Below `0.95 ×` the last congestion rate (the capacity estimate if there was one) the ramp is fast and
  reaches the zone in one step.
- Inside the zone the controller **probes** at 2% of `W_max` per second. The probe spacing doubles (up to
  2.5 s, with a proportionally larger step) when congestion keeps recurring at the same rate (±15%), which is
  a stable bottleneck.
- Above the old congestion rate, if the queue stays below 8 ms for 700 ms, the rate is forgotten and the fast
  ramp resumes. This is how it gets back to the ceiling within about 5 s after capacity returns (GOALS P4).
- The congestion rate is also forgotten after 20 s.

**Applying.** Encoder bitrate increases smaller than 1% of `B_max` are not applied. Decreases always are.

### Adaptive FEC

- Active when `abr_fec_min < abr_fec_max`. Both default to `fec_percentage`, which means fixed FEC (upstream).
- Target: `F = 100·m/(1−m)` with `m = min(2.5 × envelope, 0.8)`, rounded up to 5 and clamped to
  [`abr_fec_min`, `abr_fec_max`]. The 2.5 margin accounts for loss arriving in bursts, so the frames that are hit
  lose more than the average.
- Fast attack (every 200 ms).
- **Loss attribution.** Each tick's reported loss is either congestion loss or random loss, and only random loss
  feeds the envelope. Congestion loss is the bitrate controller's job; extra FEC would only take bitrate from
  video. A tick's loss is congestion loss when:
  - the filtered queue delay `q` is at the queueing level (`delay_threshold / 2` = 15 ms);
  - the tick's raw RTT sample shows that much queue. At the onset, the 200 ms minimum lags the queue by up to two
    ticks while the overflow loss is already reported (S4: 11 packets lost on the tick before `q` crossed, raw
    sample 77 ms on a 26 ms base). A raw delay spike alone (P3) excludes only its own tick and starts no hangover;
  - it arrives within a **hangover** of `srtt + 100 ms + one tick` after the last queueing tick. A loss is noticed
    when the following packets arrive, batched for up to 100 ms by the client (moonlight-common-c flushes FEC
    status with its 100 ms periodic ping), sent back over the path, and consumed on the next tick. `srtt` is
    still inflated right after a drain, which lengthens the hangover when it matters.
  - The bitrate controller uses the same attribution. While the filtered or the raw RTT shows the queue, all
    loss counts (it is the congestion signal). Once neither does, its loss conditions (`loss_severe`, `loss_only`,
    the clean check) see only random loss. Loss still reported from a drained queue can therefore no longer cut
    the bitrate a second time, nor delay the ramp until the 500 ms window clears.
  - Before this, the envelope took the 500 ms loss ratio on the first tick without queueing. That window still
    held the congestion loss, so every queue drain raised FEC to 40% (S4: 50.4 s) and held video at 86% of `B_max`
    for 17 s.
- **Release after a loss episode** (FEC raised by loss, not the session's starting FEC). A tick is dirty when its
  random loss alone would need more than `abr_fec_min`.
  - FEC steps down once there has been no dirty tick for `max(3 s, 2 × the longest clean gap in the episode)`.
    3 s is twice the mean clean gap of the measured Wi-Fi profiles (P2 1.4 s, P3 1.9 s, `noah/bench/profiles`),
    so a sustained process normally sends its next burst first. Gaps are roughly exponential, so a gap longer
    than twice the longest one seen so far is unlikely to belong to the same process. After one long gap the hold
    lengthens, which allows at most one partial release per episode.
  - It steps one quantum (5%) per loss window plus hangover (~730 ms at 30 ms RTT): each level is seen for a full
    window of reports before the next, so returning loss stops the release where it is needed instead of
    overshooting and re-raising. The envelope is capped at what the new level covers.
  - A single burst: FEC back at the minimum 5.1 s after it (before: 10.1 s).
- On the PC (S4 smoke, `noah/bench/results/fectune-20261129.md`): FEC stays at 10% through the drop and drain. Loss
  reported 100 ms after the queue fell was attributed to congestion. Video was back at ≥ 90% of `B_max` 4.41 s after
  capacity returned, against 22.35 s before.
- **Slow release otherwise** (starting FEC, or loss that continues at a lower level): no decrease for 10 s after
  an increase, then at most every 5 s, to the target. During a loss episode never below what the peak random loss
  of the last 10 s needs, so FEC does not dip between the bursts of sustained loss and re-raise.
- The session starts at `fec_percentage` and keeps it for 10 s.
- **At the bitrate floor** the encoder cannot go lower, so FEC is capped where `abr_min_kbps × (1 + F) ≤ W`: video
  plus FEC never exceeds the wire budget (before, FEC raised by loss stayed and the floor overshot `W`).
- **With a fixed encoder bitrate** (`B_fixed`), FEC is capped where `B_fixed × (1 + F) ≤ W_max`, and the controller
  reports `B_fixed`. `B_fixed` is the bitrate the encoder really runs at (`encoder_link_t::applied_kbps`):
  - the initial bitrate, `B_max`, when the encoder never supported live changes;
  - the creation bitrate again, if a change failed after earlier successes and the encoder took the creation
    bitrate back;
  - otherwise the last bitrate a change applied.

### Send pacing (`noah_pacing_mbps`)

- Upstream paces each frame at about 800 Mbps, so a 20 Mbps frame leaves in about 0.4 ms as one burst.
- With `noah_pacing_mbps = R` the sender spreads packets at `R`, but never below 2 × the session's wire ceiling,
  so an average frame still leaves within half a frame interval.
- It also limits each `send_batch()` to one millisecond of packets (otherwise pacing would only act between
  64-packet batches).
- `0` keeps the upstream code path exactly. The option is independent of `abr_enabled`.
- Trade-off: large IDR frames take longer to send, by `size / R`.

### Simulation results

These come from the closed-loop simulator in `tests/unit/abr_test_simulator.h`: bottleneck queue,
Gilbert-Elliott loss, ENet-like RTT, 100 ms ticks, 20 Mbps session (`B_max` 14 988), FEC 10-40%. They are
**models**, not measurements. The table gives the controller exact raw samples. The simulator's `enet_rtt` mode
instead sends one host ping per tick through the bottleneck queue (FIFO with the video), applies ENet's integer
RTT arithmetic to each acknowledgement as it arrives, and feeds the controller through `rtt_sample_estimator_t`,
as `stream.cpp` does. Its loss reports arrive as the client's do: after the queueing delay, the path RTT and up to
one 100 ms report batch. Two tests use it: the S4 drain (several acknowledgements in the drain tick; base RTT stays
≥ 25 ms on a 30 ms path, queue delay below 15 ms within 300 ms of the drain, FEC stays at the minimum, wire budget
and encoder bitrate back to ≥ 90% within 5 s) and return-path stalls on an idle link (no cut).

`DISABLED_AbrSimulationReport.*` (`tests/unit/test_abr_simulation_report.cpp`) recomputes the numbers below. Run it
with `--gtest_also_run_disabled_tests`; it writes `abr-simulation-report.txt`. Before and after the loss
attribution and release (`noah/fectune`, same simulator and seeds):

| Scenario | Before | After |
| --- | --- | --- |
| P2-like, 10-90 s | 0.19 changes/s, min 8 897 kbps (59%), FEC mean 22.0%, 12 FEC changes | 0.16 changes/s, min 8 897 kbps (59%), FEC mean 22.3%, 13 FEC changes |
| P3-like, 10-90 s | 0.38 changes/s, min 10 405 kbps (69%), FEC mean 35.7%, ends 40%, 8 FEC changes | 0.34 changes/s, min 10 405 kbps (69%), FEC mean 35.3%, ends 40%, 8 FEC changes |
| Fixed 12 Mbps bottleneck, 30-120 s | 0.63 changes/s, min 8 166 kbps | 0.62 changes/s, min 8 166 kbps |
| P4, 65 runs (5 seeds, drops of 2-26 s) | first cut 300 ms; queue p95 median 75 ms, max 150 ms; video ≥ 90%: median 2.3 s, max 4.7 s; no FEC raise | identical |
| S4 with ENet acknowledgements and report lag, 5 seeds | video ≥ 90% after 10.1 s, wire after 4.1 s; FEC peaks at 35-40% | video and wire ≥ 90% after 4.1 s; FEC stays at 10% |
| 12% random loss from 10 s | FEC up after 300 ms, 40% at 25 s | same |
| 3% random loss from 10 s | FEC up after 2.1 s (3% needs only 10% FEC, so it rises on a fluctuation), 15% at 25 s | same |
| One 200 ms burst of 20% loss | FEC 25% after 300 ms, back at 10% 10.1 s after the burst | same raise, back at 10% after 5.1 s |

The P4 queue p95 differs from the earlier table (median 40 ms) because the drop lengths here start at 2 s, where
the first overflow dominates the p95.

After the review fixes (`noah/review-fixes`: bitrate-side loss attribution, FEC capped at the floor), same report:

| Scenario | `noah/main` (fectune) | `noah/review-fixes` |
| --- | --- | --- |
| P2-like, seed 7 | 0.16 changes/s, min 59% | identical |
| P3-like, seed 11 | 0.34 changes/s, min 10 405 kbps (69%) | 0.33 changes/s, min 7 550 kbps (50%), mean 12 688 kbps |
| P2-like, 20 seeds | changes/s median 0.35 (max 0.44); min bitrate median 11 446, worst 8 897 kbps; mean 13 746 kbps | identical |
| P3-like, 20 seeds | changes/s median 0.60 (max 0.86); min bitrate median 5 163, worst 2 000 kbps; mean 10 715 kbps; FEC 37.0% | changes/s median 0.55 (max 0.86); min bitrate median 5 664, worst 2 308 kbps; mean 11 228 kbps; FEC 37.0% |
| Stable 12 Mbps | 0.62 changes/s | 0.63 changes/s |
| P4, 65 runs | video ≥ 90%: median 2.3 s, max 4.7 s; queue p95 median 75 ms | identical |
| S4 with ENet acknowledgements, 5 seeds | video and wire ≥ 90% after 4.1 s | after 3.6 s (the ramp no longer waits for drained-queue loss to leave the window) |
| FEC reaction (12% loss), single burst | 300 ms; back to 10% after 5.1 s | identical |

- **Seed 11's P3 minimum is one chance event.** The runs diverge from 17 s on: one clean tick comes earlier because
  drained-queue loss no longer counts. The lower minimum is then a single `delay` cut at 34.8 s, when two of P3's
  delay spikes fell on consecutive ticks (`q` 66 ms). In the `noah/main` run the same spikes caused no cut. Over 20
  seeds P3 is better on every measure, and P2 is unchanged.
- **The single-seed P3 row was optimistic.** Across 20 seeds the median minimum bitrate is 34-38% of `B_max`, and the
  worst seed reaches the floor (also on `noah/main`). That is P3's delay-spike behavior, recorded here rather than
  tuned.

| Scenario | Result |
| --- | --- |
| Clean / P1-like | 0 bitrate changes. FEC 20 → 10 after 10 s. Bitrate at `B_max` throughout |
| P2-like (≈1% bursty loss, jitter, 40 Mbps cap) | 15 changes in 80 s (0.19/s). Back at `B_max` |
| P3-like (≈3% bursty loss, +50-110 ms spikes in 20% of ticks, 30 Mbps cap) | 30 changes in 80 s (0.38/s). FEC 40%, bitrate ≥ 69% of `B_max` |
| P4 (60→12 Mbps for 20 s, 150 ms queue), 65 runs over 5 seeds and 13 drop lengths | first cut +300 ms. p95 queueing during the drop: median 40 ms, max 75 ms (a fixed-rate sender keeps 150 ms). Recovery to ≥90%: median 2.3 s, max 4.7 s |
| P5 (10/40 Mbps every 10 s, 100 ms queue) | 0.70 changes/s. Queue ≤ 100 ms. 0.5% loss |
| Fixed 12 Mbps bottleneck | 0.63 changes/s (the AIMD probe cycle). Queue ≤ 57 ms, no loss |
| 12% random loss, sustained | FEC to 40% within 300 ms. Two ×0.9 cuts, then stops (loss did not respond). Bitrate 69% |

## 3. Implementation map

New files:

| File | Contents |
| --- | --- |
| `src/abr/abr_controller.{h,cpp}` | pure controller, metrics CSV header and row |
| `src/abr/abr_feedback.{h,cpp}` | `SS_FRAME_FEC_STATUS` and RFI parsing, feedback accumulator, raw-RTT estimator, pacing helper |
| `src/abr/abr_link.h` | atomic hand-off of the bitrate target from the control thread to the encode thread |
| `src/abr/abr_session.{h,cpp}` | per-session runtime: ticks, metrics file, rate-limited info logs |

Hooks in upstream files (all inactive unless `abr_enabled` or `noah_pacing_mbps` is set):

| File | Hook |
| --- | --- |
| `src/stream.cpp` | handler for `0x5502`; IDR and RFI counting; `abr_tick()` (ENet ping, then tick) in the control loop, which wakes every 50 ms instead of 150 ms when ABR is on; per-frame FEC from ABR; sent-packet counting; pacing |
| `src/video.cpp` | `encode_run()` reads the link from mail `abr_link` and applies targets between frames; encoders without support (and the synchronous capture path) mark the link unsupported and log once |
| `src/video.h` | `encode_session_t::supports_live_bitrate()` and `set_bitrate()`, which default to unsupported |
| `src/nvenc/nvenc_encoder.h` | `set_bitrate()`, default unsupported |
| `src/nvenc/nvenc_base.{h,cpp}` | `set_bitrate()` through `nvEncReconfigureEncoder`, see below |
| `src/config.{h,cpp}` | the six options |
| `src/globals.h` | `MAIL(abr_link)` |
| `docs/configuration.md`, `config.html`, `Advanced.vue`, `en.json` | required by upstream's `ConfigConsistencyTest` |

`nvEncReconfigureEncoder` details:
- It reuses the saved `NV_ENC_INITIALIZE_PARAMS` and `NV_ENC_CONFIG`, so the GOP, references, preset, tuning
  and split mode are unchanged.
- It changes `averageBitRate`, and scales `vbvBufferSize` and `vbvInitialDelay` by `new / initial` bitrate, so
  the VBV keeps holding the same number of frames.
- It sets `resetEncoder = 0` and `forceIDR = 0`, and runs on the encode thread between frames (encode is
  synchronous, so nothing is in flight).
- `supports_live_bitrate()` (and `set_bitrate()`) require `NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE`, queried when
  the encoder is created.
- On failure it logs and keeps the saved configuration. `abr::apply_encoder_target()` then decides:
  - if no change ever succeeded, the encoder cannot change its bitrate live, and the link is fixed at the initial
    bitrate;
  - otherwise it retries after 15, 30 and 60 frames. After the fourth failure in a row it sets the creation bitrate
    back and fixes the link at whatever the encoder confirmed. Before, any failure latched the link and the
    controller reported `B_max` while the encoder could stay at, for example, 8 Mbps.
- It compiles against NVENC SDK 11.0, 12.0 and 13.0 headers. SDK 11 has no `reserved` field in
  `NV_ENC_RECONFIGURE_PARAMS`, so the code does not name that field.

Threads:
- Control thread: feedback, tick, ENet ping, and formatting each CSV row, which it queues without blocking.
- Metrics writer thread (one per session, `abr::metrics_writer_t`): opens the file, writes the rows and flushes.
  A bounded queue (1024 rows) sits between the two; rows are dropped and counted when it is full.
- Video send thread: atomics only (FEC load, sent counters).
- Encode thread: atomics only (target and applied values).

### Configuration

```
abr_enabled = enabled
abr_min_kbps = 3000          # floor, default 2000
abr_fec_min = 10             # -1 (default) = fec_percentage
abr_fec_max = 40             # -1 (default) = fec_percentage
abr_metrics_path = abr-metrics   # dir, or name.csv -> name_<session>_<ms>.csv; one file per session; relative = config dir
noah_pacing_mbps = 0         # e.g. 100-200 to try pacing
```

These are the suggested starting values for the owner's 20 Mbps setup. `fec_percentage` stays at 20 and defines
the wire ceiling.

### Metrics CSV columns

Every session writes its own file, at most 64 MiB (about 12 h). An existing path that is not a regular file is
refused.

One row per tick:
- `t_ms`, time since the first tick.
- Per-tick input: `packets_sent`, `bytes_sent`, `packets_lost`, `blocks_reported`, `blocks_unrecoverable`,
  `rfi_requests`, `idr_requests`.
- RTT: `rtt_sample_ms`, `srtt_ms`, `rttvar_ms`, `base_rtt_ms`, `short_rtt_ms`.
- Derived signals: `queue_delay_ms`, `delay_gradient`, `capacity_kbps` (nonzero on cuts with an estimate),
  `loss_ratio`, `loss_envelope`, `lossy_ticks`, `events`, `sent_kbps`.
- Decision: `congested`, `reasons` (`+`-joined), `action` (`warmup`, `hold`, `decrease`, `increase` or
  `probe`), `wire_budget_kbps`, `bitrate_kbps`, `fec_percentage`.
- Flags: `bitrate_changed`, `fec_changed`, `adapt_bitrate` (0 once the encoder refused a live change).

Logs (info level):
- One line when a session starts with ABR.
- Bitrate and FEC changes, at most one line per second, with a count of the changes it folded in.
- The fixed-bitrate fallback, once.
- A session summary at the end.

## 4. Verification

- `test_sunshine --gtest_filter='Abr*'` runs 55 tests: controller scenarios, feedback parsing, link, session and
  metrics, and config parsing.
- The full Linux suite and `ConfigConsistencyTest` were run on NOAH in an Ubuntu 24.04 / GCC 14 container.
- The Windows build of `noah/abr` goes through `noah/build/build-windows.ps1`.

## 5. Open questions for tuning

1. **P2/P3 loss shape.** The thresholds assume bursty Wi-Fi loss shows no queueing. Compare the real
   `queue_delay_ms` during AWDL bursts in the CSV. If spikes leak through the 200 ms minimum, widen it to 300 ms
   (better P3 stability, but about 20 ms worse P4 p95).
2. **FEC margin 2.5 and range 10-40%.** Check `blocks_unrecoverable` against `fec_percentage` in the CSV. The
   per-block loss fraction from FEC status could size FEC more directly than the window envelope.
3. **Stable bottleneck below the request.** The controller makes 0.6 changes/s there (the AIMD probe cycle). That
   case is not one of the steady GOALS profiles (P1-P3 caps are above 20 Mbps), but it appears at 40 Mbps or on
   poor links. A longer probe backoff trades this against P4 recovery time.
4. **Loss-only cuts.** Keep the gentle ×0.9 cut for loss with no queueing (a hedge for policers and shallow
   queues), or rely on FEC alone?
5. **Pacing rate.** Start BENCH at `noah_pacing_mbps` 100 and 200 on P2/P3. Watch host latency and IDR send
   time.
6. **Bitrate change cost.** NVENC reconfiguration without an IDR may briefly over- or undershoot the VBV. Check
   frame sizes after a change in the NVENC debug log ("encoded frame sizes").
7. **Benchmark definition.** "≥ 90% of requested bitrate" for P4: upstream's own encoder bitrate is 75% of the
   requested 20 Mbps (it deducts FEC and audio), so the comparison should be against `B_max` or the baseline's
   clean bitrate.
