# Decode failures with `packetsize = 1256`, 2026-11-29

Branch `noah/decodefail`. The question: why the owner's MacBook (Moonlight-qt 6.2.0, VideoToolbox HEVC) keeps
getting `-12909` (kVTVideoDecoderBadDataErr), then a decoder reset and a black screen, while streaming from the
stock Sunshine `v2026.914.233613`. The bench's software decoder also rejected occasional complete P frames.

## Root cause

Sunshine's `packetsize` limit (upstream PR #5153, in this release) is incompatible with FEC recovery in
moonlight-common-c. Every FEC-recovered data shard that is not the last one in its frame gets
(client packet size − server packet size) zero bytes inserted into the bitstream.

1. The client negotiates `x-nv-video[0].packetSize = 1392`. With `packetsize = 1256` Sunshine logs
   `packetsize limit: 1392 -> 1256 bytes` and sends 1256-byte packets. Nothing in the protocol tells the client.
   Moonlight-qt's log for the Mac shows the same limit.
2. moonlight-common-c (`f900dd47`, and still on `master`) gives every recovered data packet the negotiated length.
   It calls `queuePacket(..., StreamConfig.packetSize + dataOffset, ...)` in `RtpVideoQueue.c` `reconstructFrame()`.
   It also asserts this length for every received non-EOF packet (`RtpVideoQueue.c:738`,
   `length - dataOffset == StreamConfig.packetSize`, debug builds only).
3. Reed-Solomon recovery works on 1392-byte zero-padded shards. Bytes 1256 to 1392 of a recovered shard are
   therefore zeros. For H.264 and HEVC the depacketizer appends whole packets and trims only AV1's last packet
   with `lastPayloadLen`, so 136 zero bytes land inside the slice NAL.
4. The decoder gets corrupt slice data:
   - FFmpeg software HEVC rejects about 2% of these frames (`cu_qp_delta ... outside the valid range`,
     `Invalid data found`). It shows the rest corrupted, and with `OUTPUT_CORRUPT` that corruption carries into
     later P frames until the next IDR.
   - VideoToolbox returns `-12909`.
   - Moonlight-qt does not log FEC recovery. That is why many failures have no unrecoverable-frame or RFI line
     before them.

This explains the pattern:
- It needs loss small enough for FEC to fix: random single-packet loss such as the owner's Wi-Fi at 1-3%, or P1.
- Burst loss (P2, P3) takes out whole frames instead, so it triggers RFI or IDR and few recoveries.
- No loss (P0) never fails.
- The 11-27 Mesh session had little loss, so it had one reset. Moonlight connected through `127.0.0.1`, which it
  treats as local, so it also asked for 1392.

## Evidence

### Existing bench data, before this branch

Every frame from every bench session since 2026-11-28, 101 runs, all with stock or fork Sunshine and
`packetsize = 1256`:
- Frame sizes for H.264/HEVC are whole shards (`(bytes + 8) mod 1240 == 0`), because the trailing padding is kept.
- A frame with *k* recovered shards is 136·*k* bytes larger.

| Frames | Count | Rejected by FFmpeg (`send_fail`) |
| --- | --- | --- |
| Whole-shard size (no recovery) | 707 352 | **0** |
| Size + 136·*k* (*k* recovered shards) | 11 095 | **243 (2.2%)** |
| Other offsets | 3 | 0 |

Every rejection in the history was a frame with at least one recovered shard. By profile, P1 had 197 at
20 and 40 Mbps, P4 18, P5 22, P2 1, P3 0 and P0 0.

### Instrumented bench runs

Client changes (this branch):
- `noah-bench-client --packet-size N --codec hevc|h264 --no-rfi`.
- moonlight-common-c is built with `FEC_VERBOSE`. That only adds its own "Recovered N video data shards from
  frame F" log line, which the client turns into a per-frame `fec_shards` column.
- `dec_errs` counts libavcodec error messages per frame.
- `zero_run` is the longest run of zero bytes followed by more data. NVENC Annex B output never has more than
  3 zeros in a row inside a P frame, so a run of 16 or more means bytes were inserted.
- `--client-variant fix` uses moonlight-common-c with
  [`client/patches/mlc-recovered-shard-length.patch`](../client/patches/mlc-recovered-shard-length.patch):
  a recovered shard gets the length of the shards that were received.

Per-run numbers: `noah/bench/fecstat.py <session dir>...`. Every run uses stock Sunshine (`SunshineService` config unchanged) unless the arm says otherwise. Runs are 90 s
and functional, so the whole run is counted. "Corrupt" means a P frame with `zero_run ≥ 16`. "Rejected" means
`avcodec_send_packet()` failed.

| Cond | Sunshine | Client | mlc | Profile, Mbps | Runs | Frames decoded | FEC-recovered frames | of those corrupt | of those rejected | Other frames corrupt / rejected | RFI req | IDR req |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| A (A2, A3) | stock, limit 1256 | HEVC 1392, RFI | stock | P1 20+40 | 4 | 21421 | 988 | 956 | 15 | 0 / 0 | 4 | 15 |
| A, first run (no zero_run column yet) | stock, limit 1256 | HEVC 1392, RFI | stock | P1 20+40 | 2 | 10726 | 413 | – | 2 | – / 0 | 4 | 2 |
| B | stock, limit 1256 | HEVC **1248**, RFI | stock | P1 20+40 | 2 | 10734 | 411 | 0 | 0 | 0 / 0 | 0 | 0 |
| C (C, C2) | stock, limit 1256 | HEVC 1392, RFI | **fix** | P1 20+40+40+40 | 4 | 21471 | 974 | 0 | 0 | 0 / 0 | 0 | 0 |
| H | `base-nocap` (**no limit**) | HEVC 1392, RFI | stock | P1 20+40 | 2 | 10730 | 748 | 0 | 0 | 0 / 0 | 0 | 0 |
| D | stock, limit 1256 | **H.264** 1392 | stock | P1 20+40 | 2 | 10674 | 418 | 407 | 27 | 0 / 0 | 0 | 27 |
| E | stock, limit 1256 | **H.264 1248** | stock | P1 20+40 | 2 | 10740 | 415 | 0 | 0 | 0 / 0 | 0 | 0 |
| F1 | stock, limit 1256 | HEVC 1392, RFI | stock | P2 20 | 1 | 5144 | 5 | 4 | 0 | 0 / 0 | 222 | 0 |
| F2 | stock, limit 1256 | HEVC 1392, **no RFI** | stock | P2 20 | 1 | 5117 | 4 | 4 | 0 | 0 / 0 | 0 | 45 |
| F3 | stock, limit 1256 | HEVC 1248, RFI | stock | P2 20 | 1 | 5150 | 6 | 0 | 0 | 0 / 0 | 215 | 0 |
| F4 | stock, limit 1256 | HEVC 1248, **no RFI** | stock | P2 20 | 1 | 5135 | 10 | 0 | 0 | 0 / 0 | 0 | 43 |
| G | stock, limit 1256 | HEVC 1392, RFI | stock | P0 20 | 1 | 5366 | 0 | 0 | 0 | 0 / 0 | 0 | 0 |

Sessions (NOAH `~/.local/share/noah-bench/results/`):
- A: `20261129-140613`, `-145816`, `-150801`; B: `-141226`; C: `-141832`, `-151409`; D: `-142438`; E: `-143045`.
- F1–F4: `-143651`, `-150423`, `-144033`, `-144412`; G: `-144752`; H: `-145131`.
- Every session is `-functional`.
- Stock `sunshine.conf` and `apps.json` were byte-identical after all 14 sessions (`stock_config_identical: true`).

In the corrupt frames the inserted run is exactly 136 zero bytes (137 when the byte before was also 0): 959 of
988 recovered frames in A2 and A3. The other 29 had their last shard recovered, so their zeros trail the NAL and
are harmless. FFmpeg rejected 15 of the 956 corrupt frames, 1.6%, and showed the rest.

### Per hypothesis

1. **FEC-recovered frames are corrupt: confirmed.** The cause is the packet size mismatch, not Sunshine's FEC
   encoder.
   - With the mismatch, 97% of FEC-recovered P frames carry inserted zeros (956 of 988; H.264 407 of 418). The few that do not had their
     last shard recovered, where the zeros trail the NAL.
   - Every rejection was one of these frames.
   - Without the mismatch, the same profile gives 0 corrupt and 0 rejected frames among a similar number of
     recovered frames. That holds for client 1248 < limit, for no limit, and for the patched client.
   - Sunshine's shard padding and last-packet handling are fine: the recovered bytes match once the length is
     right.
2. **RFI-produced frames are bad for decoders: not supported.**
   - P2 with RFI (F1, F3): 437 RFI requests. Outside the FEC-recovered frames, 0 were corrupt and 0 rejected.
   - Without RFI (F2, F4), 88 IDRs, also 0.
   - Bench limit: this is FFmpeg, not VideoToolbox. A VideoToolbox-specific RFI problem is not excluded, but
     nothing points to one.
3. **The HEVC bitstream itself: not supported.**
   - P0 had 0 failures in 5 366 frames.
   - No frame without a recovered shard has ever failed: 707 352 historical frames plus every frame in this
     branch's runs.
   - H.264 under the same P1 loss fails the same way (D: 407 of 418 recovered frames corrupt). FFmpeg's H.264
     decoder rejects more of them than HEVC: 27, against 15 in twice as many HEVC runs. So H.264 is **not** a
     fix while the limit is set.
4. **packetsize: confirmed as the trigger.**
   - With client 1392 and the 1256 limit, corruption appears on every profile with loss.
   - With client 1248, which is under the limit so Sunshine does not change it, or with the limit off (`base-nocap`
     arm, `packetsize = 0`), there are 0 corrupt frames.
   - What matters is the mismatch, not the value 1256 or 1256 not being a multiple of 16. The client rounds to
     16, and 1248 vs 1256 has no mismatch because Sunshine only lowers sizes.

## Fix

No host-only code change can keep a smaller packet size and stay compatible with unmodified clients:
- The client builds a recovered shard from zero-padded shards of the size it negotiated.
- So the bytes past the server's packet size are always zeros, whatever the server sends.
- The client then appends those zeros to the frame.
- The fix has to make the two sizes agree.

- **Host (owner config, lead's decision; not changed here):** remove `packetsize = 1256` from the stock
  `sunshine.conf`, or set it to 0.
  - On the LAN, 1392-byte packets fit a 1500 MTU.
  - The bench run with the limit off (arm `base-nocap`) has 0 corrupt frames.
- **Client (where a small packet is needed, for example the Mesh path through the Mac's `127.0.0.1` relay):**
  set Moonlight-qt's packet size to the Mesh-safe value with the hidden setting.
  - Command: `defaults write com.moonlight-stream.Moonlight packetsize -int 1248`, with Moonlight quit.
  - `streamingpreferences.cpp` `SER_PACKETSIZE`, read in `session.cpp`; `--packet-size` on the command line.
  - The Mac has `packetsize = 0` today (default 1392).
  - Any value ≤ the server limit works. Moonlight then uses `STREAM_CFG_LOCAL` with that size.
- **Upstream:** two bug reports, not filed.
  - moonlight-common-c should size a recovered shard from the received ones. That is the patch used here, which
    gives 0 corrupt frames with the mismatch.
  - Sunshine's `packetsize` documentation should say that it breaks FEC recovery for clients that are not told,
    or Sunshine should warn when the limit applies.

## Not proven

- The bench decodes in software. That VideoToolbox's `-12909` comes from these frames is inferred:
  - the same frames, the same loss conditions, and the same lack of log lines;
  - VideoToolbox is known to be stricter than FFmpeg.
  - The proof is the owner's next HEVC session after the sizes agree.
- The owner's VideoToolbox H.264 test should show the same failures while the limit is set, because H.264 has the
  same mechanism and fails in the bench.
- Upstream issue search found no existing report:
  - searched for `-12909`, "Resetting decoder due to consistent failure", VideoToolbox and packetsize in
    `moonlight-stream/moonlight-qt`, `moonlight-stream/moonlight-common-c` and `SunshineStream/Sunshine`;
  - PR #5153's discussion mentions only fragmentation and Moonlight's own `packetSize` option, not FEC.
