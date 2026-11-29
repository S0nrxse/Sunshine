# Review fixes, 2026-11-29

Branch `noah/review-fixes`, from `noah/main` `88c91361`. Commits:
- `b20a8ec8`: upstream control-parsing bugs, separate so they can be reported;
- `d9684f7b`: ABR fixes and tests;
- `cd533318`: CMake option;
- `b79e4a91`: formatting;
- this document.

Each finding was checked in the code before it was changed.

## Findings

| # | Finding | Status | Evidence and change |
| --- | --- | --- | --- |
| 1 | A failed reconfigure after a success latches `unsupported`; the controller reports `B_max` while the encoder stays low | **Fixed** | Confirmed: `apply_encoder_target()` latched on any failure, and `set_adapt_bitrate(false)` reset the budget to `W_max` while `compute_bitrate()` returned `max_bitrate_kbps`. Now (1) only a failure before any success latches; (2) after a success it retries after 15, 30 and 60 frames, then sets the creation bitrate back and fixes the link at the bitrate the encoder confirmed (`applied_kbps`); (3) the fixed mode reports that bitrate and sizes FEC from it; (4) `supports_live_bitrate()` and `set_bitrate()` require `NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE` |
| 2 | The ENet QPC patch applies to every Windows build | **Fixed** | Confirmed: `if(WIN32)` alone. Now CMake option `SUNSHINE_NOAH_ENET_QPC` (default `ON`, shown in both PC CMake caches), documented as fork-wide in ABR.md, `noah/build/README.md` and `noah/patches/README.md`. The `OFF` path is a one-line condition, checked by reading only; no Windows build was configured with it |
| 3 | Metrics CSV I/O on the control thread under the sessions lock | **Fixed** | Confirmed: `open_metrics()` and `std::ofstream` writes and flushes ran in `tick()`. Now `metrics_writer_t`: one writer thread per session and a bounded queue of 1024 rows. A full queue drops the row and counts it; the count is logged at session end. `tick()` only formats the row and pushes it. `BOOST_LOG` there goes to Sunshine's asynchronous sink |
| 4 | Overflow from a client-supplied bitrate | **Fixed** | Confirmed: `config.monitor.bitrate` is `(int)` of a client `int64`. Now `make_params` clamps it to [1, 1 000 000] kbps, the pacing ceiling is computed in `int64`, and every rate conversion saturates (`saturate_int`) instead of using `std::lround` (32-bit `long` on Windows) or unchecked casts |
| 5 | FEC-status counters can wrap | **Fixed** | Confirmed (plain `+=`). Now saturating adds, and at most 1024 FEC reports count per tick |
| 6 | FEC above `fec_min` at the bitrate floor overshoots the budget | **Fixed** | Confirmed: `compute_bitrate()` clamped video up to the floor without lowering FEC. The existing `NeverLeavesBoundsUnderExtremeLoss` fails once the bounds helper stops exempting the floor. FEC is now capped where `abr_min_kbps × (1 + F) ≤ W` |
| 7 | Metrics files: per session, size cap, non-regular target | **Fixed** | Confirmed: a `.csv` path was appended to by every session. Now `name.csv` becomes `name_<session>_<ms>.csv`, a file stops at 64 MiB, and an existing non-regular path is refused. `docs/configuration.md` and the web UI text are updated |
| 8a | Encrypted control path: check `plaintext.size() >= 4` | **Disputed as stated, real bug next to it, fixed** | Unreachable: the runt check rejects `length < 24`, so the tagged cipher is ≥ 20 bytes, and AES-GCM has no padding and strips a 16-byte tag (`gcm_t::decrypt`), so the plaintext is ≥ 4 bytes. The handler did read `length` and `seq` without checking that the payload holds them, and never checked `length` against the packet, so the cipher view could run past the received data. Both are now checked (`payload_slice`), and the plaintext split is checked anyway (`split_encrypted_plaintext`). The legacy `IDX_INPUT_DATA` handler had the same unchecked (and possibly negative) `int32` length; fixed too |
| 8b | RFI handler reads 16 bytes unchecked | **Fixed** | Confirmed, also through an unaligned `int64_t *`. Now `parse_invalidate_ref_frames()`: at least 16 bytes, `memcpy`. `abr::parse_rfi_request` is deleted: it was unused and read a different layout (two `uint32` from 12 bytes) |
| 9 | Tests | **Done** | See below. `ControlPacketCarriesFrameFecStatus` only parsed an unencrypted packet. It is renamed `UnencryptedControlPacketYieldsTheFrameFecStatusPayload`, and `DecryptedControlMessageYieldsTheFrameFecStatusPayload` now tests the encrypted split |
| 10 | Old windowed loss after a drain can cause an extra cut | **Fixed** | Loss attribution now runs before the bitrate step. While neither the filtered nor the raw RTT shows the queue, the bitrate controller's loss conditions see only random loss. On the PC: no decrease after capacity returned. Before, `loss_severe` was flagged on three ticks after the drain |

Noted, not changed: the standalone NVENC encoder is created at the client's bitrate and ignores
`video.max_bitrate` (upstream behavior, same in the tag). ABR's `B_max` matches what the encoder is created with.

## Tests

| Where | What | Result |
| --- | --- | --- |
| NOAH container (Ubuntu 24.04 / GCC 14) | `Abr*:ConfigConsistency*:ControlPacketTests.*:Nvenc*` | `[  PASSED  ] 91 tests` |
| same | full suite | 651 passed, 14 skipped, 0 failed. The AudioTest, EncoderTest and MouseHIDTest suite setups need devices the container lacks, as before |
| same, fixes disabled in the build tree | `FecFitsTheBudgetAtTheBitrateFloor`, `LossReportedAfterTheQueueDrainsDoesNotCutTheBitrate`, `NeverLeavesBoundsUnderExtremeLoss` | all 3 fail |
| Gaming PC, `-Tests` build `b79e4a9108` | `Abr*:ConfigConsistency*:ControlPacketTests.*:NvencSetBitrateTests.*` | `[  PASSED  ] 86 tests`, including the 5 fake-table NVENC tests |
| Gaming PC, plain build afterwards | `builds\b79e4a9108\sunshine.exe` | `cb9ee0ef5d5a…` (the `-Tests` build gave `b4e08c2e…`) |

New tests:
- link: first failure, retry with backoff then restore, unrestorable encoder, transient failure;
- controller: fixed-mode reporting at 8 Mbps, FEC at the floor, drain without a cut;
- session: fixed encoder after a failed change;
- metrics writer: size cap, non-regular target, full queue;
- range and counters: huge client bitrate (`make_params` and controller), pacing with a huge ceiling, counter saturation and the report cap;
- control parsing: encrypted payload split, short plaintext, short RFI, slice bounds;
- `nvenc_base::set_bitrate` (Windows, fake function table): VBV scaling, equal-bitrate return, > `UINT32_MAX` and 0 rejected, failure keeps the saved configuration, missing capability.

Simulation before/after: ABR.md, section 2 (no regression over 20 seeds; S4 with ENet acknowledgements 4.1 → 3.6 s).

## S4 smoke on the PC

Setup:
- arm `abr` with build `b79e4a9108`;
- Desktop app at the login screen, 20 Mbps (`B_max` 14 988 kbps), 90 s, `--functional`;
- run `20261129-005826-functional`.

The impairment steps landed at CSV t = 30.287 s and 50.287 s.

| | `noah/main` (fectune run) | `noah/review-fixes` |
| --- | --- | --- |
| First cut after the drop | +0.59 s | +0.22 s |
| Decreases after capacity returned | 0 (`loss_severe` flagged on 3 ticks) | 0 (not flagged) |
| Encoder bitrate ≥ 90% of 14 988 kbps | +4.41 s | **+3.43 s** (goal ≤ 5 s: met) |
| Bandwidth budget ≥ 90% | +4.41 s | **+3.43 s** |
| At the ceiling | +4.96 s | +3.93 s |
| FEC | 10% throughout | 10% throughout |

Metrics CSV from the writer thread:
- `abr_1_1795931969652.csv`, announced in the log as before;
- 1 header, 902 rows of 30 fields each, `t_ms` 0 to 90 103, monotonic, 10.0 rows/s (tick gaps 50-149 ms);
- no dropped-row, size-cap or open warnings in the log.

Stream health: 2 435 frames, 778 lost (at 51 s, the drop), 3 stalls (the drop). Sunshine CPU 0.112%, private WS
82.4 MB.
