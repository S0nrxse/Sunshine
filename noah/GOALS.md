# Sunshine-NOAH goals and benchmark method

Owner: Peyton. Lead: NOAH (Claude Code). Started 2026-11-28.

The fork adds network adaptation to Sunshine for one setup: the gaming PC (Windows 11, Ryzen 5 5600X,
32 GB, RTX 3060 NVENC, 5 GHz Wi-Fi) streaming to a MacBook Air M4 (Moonlight 6.2.0, Metal renderer)
over Cloudflare WARP Mesh, often from weak remote Wi-Fi. It must also never be worse than upstream
on a clean link.

## Fixed stream settings

All benchmark runs use these unless a run says otherwise:
- 1920x1080, 60 fps, HEVC Main
- Client-requested bitrate 20 Mbps (the owner's setting). P0 and P1 also run at 40 Mbps.
- Sunshine `packetsize = 1256`, other config as in production
- The same deterministic high-motion workload clip, launched as a Sunshine app

## Normalization

Network conditions change from day to day, so absolute numbers from real networks cannot be
compared. Instead:

1. **Synthetic, seeded impairment.** Each comparison runs the bench client through the same
   impairment profile (below), applied with Linux `netem` (or the bench relay) inside WSL on the
   same PC. Seeds are fixed wherever the tool allows. Profile parameters come from measurements
   of the real paths.
2. **Paired A/B, interleaved.** The baseline is the upstream tag `v2026.914.233613`, built by the
   same pipeline with the fork features disabled. As a sanity check, also compare against the
   installed stock release.
   - Runs alternate A, B, A, B, at least 3 per arm per profile, 90 s each with the first 10 s
     discarded.
   - Report the median and min-max.
   - The fork wins a metric only if its median beats the baseline's and the two ranges do not
     overlap, or with a Mann-Whitney p < 0.05 when there are 5 or more runs.
3. **Relative to the profile.** Report goodput as a fraction of the profile's capacity. Report
   latency as excess latency, meaning measured RTT minus the profile's configured base RTT.
4. **Quiet host.** Take no measured run while a build, another bench run or a user session uses
   the PC. Record CPU load before each run, and discard a run if the background load is above 5%.

## Impairment profiles

Profiles apply to both directions unless noted. "Down" means PC to client. Each profile has a
seed.

| ID | Models | Parameters |
| --- | --- | --- |
| P0 `lan-clean` | ceiling, regression guard | none |
| P1 `mesh-good` | Mesh path, home-quality Wi-Fi | RTT 30 ms; jitter normal, sigma 2 ms; 0.1% random loss; cap 60 Mbps (measured Mesh UDP) |
| P2 `remote-wifi` | Mac on weak remote Wi-Fi, AWDL guard on (measured 2026-11-28: 4.5/6.8/15.5 ms, sd 2.1) | RTT 35 ms; jitter sigma 3 ms with 2% of packets +10-15 ms; Gilbert-Elliott burst loss averaging about 1%; cap 40 Mbps |
| P3 `remote-wifi-bad` | same Wi-Fi with AWDL on (measured 2026-11-27: about 1 in 5 pings at 50-110 ms; 3.4% frames lost) | RTT 35 ms; delay spikes of +50-110 ms in about 20% of 100 ms windows; bursty loss averaging about 3%; cap 30 Mbps |
| P4 `capacity-drop` | someone else starts using the Wi-Fi, bufferbloat | P1, but down capacity steps 60 → 12 Mbps at t=30 s for 20 s, then back; 150 ms queue |
| P5 `capacity-wobble` | contended link | P1, but down capacity alternates 10 and 40 Mbps every 10 s; 100 ms queue |

## Metrics

Collected per run, as CSV plus a summary JSON.

- **Smoothness:**
  - Delivered fps: complete, decodable frames per second.
  - Unrecoverable frame loss %.
  - Stall count, and total stall ms per minute. A stall is a gap of more than 50 ms between
    delivered frames.
  - IDR and RFI request counts.
- **Latency:**
  - Host processing latency (from Sunshine's frame header): median and p95.
  - Excess RTT during the stream: median and p95.
  - Frame inter-arrival jitter.
- **Quality proxy:**
  - Delivered video bitrate, and its ratio to the requested bitrate and to the profile's
    capacity.
  - Bitrate changes per minute (oscillation).
- **Host resources:**
  - Sunshine process CPU, as a percentage of all 12 threads: average and p95.
  - Private working set: average, peak, and growth over a 30-minute soak.
  - NVENC utilization.
  - Idle RAM with no session.

## Targets

The fork, with its features enabled, against the baseline:

| Area | Target |
| --- | --- |
| P0, P1 (clean) | No regression. Delivered fps ≥ baseline -0.5%. Delivered bitrate ≥ 98% of the baseline's delivered bitrate on the same profile. Upstream encodes about 75% of the requested 20 Mbps (14,988 kbps) after FEC and overhead. Host latency median ≤ baseline +0.3 ms. No extra stalls. |
| P2 | Stall ms/min at least 30% lower. Delivered fps ≥ baseline. |
| P3, P5 | Stall ms/min and unrecoverable frame loss each at least 50% lower. |
| P4 | p95 excess RTT during the drop at most 50% of baseline. Stall ms/min at least 50% lower. Back to ≥ 90% of the baseline's clean (P1) delivered bitrate within 5 s after capacity returns. |
| Stability | In a steady profile, no more than 1 bitrate change per 2 s, and no limit cycles. |
| CPU | Average ≤ baseline +0.5 percentage points (of the whole machine). |
| RAM | Private working set ≤ baseline +10 MB. Soak growth < 5 MB per 30 min. |
| Real world | Mac over Mesh from remote Wi-Fi, Moonlight overlay for 5+ minutes: rendering ≥ 58 fps, frames dropped by network < 1%, latency variance below the baseline session. Done with the owner. |

A target that is not met is reported as not met, with the numbers. Targets are not quietly
lowered.
