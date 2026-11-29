# Millisecond ENet clock on Windows, 2026-11-28

Branch `noah/enetclock`, commit `7ddeef32`, built on top of `noah/main` `48106a68`. Earlier result:
[rttfix-20261128.md](rttfix-20261128.md). Design: [../../ABR.md](../../ABR.md), section 1. Patch:
[../../patches/README.md](../../patches/README.md).

## Change

- ENet's `enet_time_get()` on Windows was `GetTickCount()`, which advances in ~15.6 ms steps.
- `noah/patches/enet-win32-qpc-clock.patch` replaces it with `QueryPerformanceCounter()` milliseconds. The value is
  still a wrapping `enet_uint32`, and `enet_time_set()` keeps the same base.
- The Windows build compiles `win32.c` from a patched copy in the build tree (`noah/patches/noah_patches.cmake`).
  The submodules stay pristine: `git status` in the PC's ENet submodule is empty after the build.
- Linux does not include the patch step.

Why QPC: Sunshine does not hold `timeBeginPeriod(1)`. While streaming it calls `NtSetTimerResolution()` and uses
`timeBeginPeriod(1)` only as a fallback (`src/platform/windows/misc.cpp`).

## Tests

| Where | What | Result |
| --- | --- | --- |
| NOAH container (Ubuntu 24.04 / GCC 14), standalone CMake project around the pinned ENet | patch step | applies, target compiles `noah-patched/.../win32.c`. Re-configure leaves the copy untouched ("no work to do"). An already-patched source fails configure with the `git apply` error. A CRLF checkout applies |
| NOAH container, full project at `deabcd08` and `7ddeef32` | `test_sunshine --gtest_filter='Abr*:ConfigConsistency*'` | `[  PASSED  ] 56 tests`. No patch step on Linux |
| Gaming PC, `pc.sh build noah/enetclock -Tests` (`7ddeef3247`) | `test_sunshine.exe --gtest_filter="Abr*:ConfigConsistency*"` | `[  PASSED  ] 56 tests` (382 ms) |
| Gaming PC, plain build afterwards | `builds\7ddeef3247\sunshine.exe` | `610a95be502a…` (the `-Tests` build gave `157dcbde…`) |

The first PC build failed at configure with the patch error, as designed. The cause was the helper, not the patch:
`file(WRITE)` wrote CRLF on the MSYS2 build. It now copies byte-exact and runs `git apply --ignore-whitespace`
(commit `7ddeef32`).

## S4 smoke

Same setup as before:
- arm `abr` with build `7ddeef3247`;
- Desktop app at the login screen, 20 Mbps (`B_max` 14 988 kbps), 90 s, `--functional`;
- run `20261128-235305-functional`.

The impairment steps landed at CSV t = 30.057 s (60 → 2 Mbps) and 50.057 s (back to 60 Mbps).

### Host RTT samples (`rtt_sample_ms`, uncongested ticks: 3-29 s and 55-90 s)

| ms | rttfix, GetTickCount (n = 608) | enetclock, QPC (n = 610) |
| --- | --- | --- |
| 14-18 | 124 | 0 |
| 19-24 | 0 | 0 |
| 25-28 | 0 | 31 |
| 29 | 26 | 67 |
| 30 | 87 | 99 |
| 31 | 217 | 122 |
| 32 | 87 | 101 |
| 33 | 66 | 103 |
| 34-38 | 0 | 87 |
| 39-47 | 0 | 0 |
| 48 | 1 | 0 |
| p5 / p50 / p95 | 15 / 31 / 33 | 28 / 31 / 34 |

- The low mode at one 15.6 ms step (14-18 ms) is gone. The samples form one continuous distribution around the
  path RTT, which matches the network-level calibration of the same netem delay (31.9 ms p50, 34.5 ms p95).
- Before, the 29-33 ms band was the 31.25 ms step plus the estimator's ±2 ms, with nothing between 19 and 28 ms or
  between 34 and 47 ms. Now 34-38 ms appear, so the samples are no longer stepped.
- The 30 s minimum (`base_rtt_ms`) is now 25-27 ms on the idle parts, against 14 ms before. Idle queue delay is
  0-10 ms (p95 7 ms, no tick ≥ 15 ms), against 16-19 ms on most ticks before.

### Reaction and recovery

| | rttfix (GetTickCount) | enetclock (QPC) |
| --- | --- | --- |
| First cut after the drop | +0.66 s (`delay`), 14 988 → 8 175 kbps | +0.68 s (`delay`), 14 988 → 8 175 kbps |
| Floor (2 000 kbps) reached | 34.0 s | 32.9 s |
| First increase after capacity returned | never | +1.8 s (51.84 s) |
| Wire budget ≥ 90% of `W_max` | never | **+4.35 s** (54.41 s) |
| Encoder bitrate ≥ 90% of `B_max` | never | **+22.35 s** (72.41 s) |
| Encoder bitrate at the end | 2 000 kbps | 14 988 kbps (ceiling), FEC 10% |

**Against the ≤ 5 s P4 recovery goal:**
- The bandwidth controller meets it. The wire budget (video plus FEC) is back at ≥ 90% of its ceiling in
  4.35 s, with seven increases, the 1 s clean wait and the fast ramp as designed.
- The encoder bitrate does not meet it.
  - During the drain the late loss reports, which arrive while the queue is already empty, raised FEC to 40%
    (`loss_severe`, 50.42 s).
  - At 40% FEC the video share of the ceiling is 12 846 kbps (86% of `B_max`). The ramp reached that at +4.85 s.
  - FEC release is slow by design (10 s hold after an increase, then 5 s steps): 40 → 35% at 67.3 s, → 20% at
    72.4 s. Only then is video back at `B_max`.
- That is FEC tuning, not RTT measurement, and is not changed here. Options for the tuning round:
  - Do not count loss reported within one RTT after the queue empties as loss without queueing.
  - Let the FEC release start once the loss window has been clean for a few seconds.

### Stream health (same 2 Mbps drop in both runs)

| | rttfix | enetclock |
| --- | --- | --- |
| Frames received / lost | 2 436 / 767 | 2 449 / 787 |
| IDR / RFI requests | 252 / 119 | 267 / 119 |
| Stalls (longest) | 3 (19.9 s, the drop) | 3 (19.9 s, the drop) |
| Sunshine CPU avg | 0.116% | 0.117% |
| Private WS avg | 83.6 MB | 83.7 MB |

- No disconnects or ENet timeouts in either log.
- ENet retransmission counts are not exported, so the effect of the tighter retransmission timeout
  (ABR.md, section 1) is shown only by the absence of timeouts and by unchanged control-stream behavior.
