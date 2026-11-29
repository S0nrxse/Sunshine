"""Sunshine-NOAH bench analysis: per-run metrics (summary.json) and session report.

All metrics follow noah/GOALS.md and are computed over the measured window, which starts
`warmup_s` (10 s) after stream start and ends at the requested duration. Definitions are in
noah/bench/README.md ("Metrics"). Only the Python standard library is used.
"""
import csv
import json
import math
import re
import statistics
from datetime import datetime, timedelta, timezone
from pathlib import Path

STALL_GAP_MS = 50.0

# Sunshine log lines that announce an encoder bitrate change. Stock Sunshine never changes the
# bitrate during a session. The ABR work must log one line per change that matches this
# (see README "Bitrate changes"), e.g. "abr: bitrate 20000 -> 15000 kbps".
ABR_LOG_RE = re.compile(r"abr\b.*?bitrate\D*(\d+)\s*->\s*(\d+)", re.IGNORECASE)
SUNSHINE_TS_RE = re.compile(r"^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3})\]")


# ------------------------------------------------------------------------------- helpers

def pct(values, p):
    """Percentile with linear interpolation (p in 0..100)."""
    v = sorted(values)
    if not v:
        return None
    k = (len(v) - 1) * p / 100.0
    lo, hi = math.floor(k), math.ceil(k)
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def mean(values):
    return sum(values) / len(values) if values else None


def r(x, nd=3):
    return None if x is None else round(x, nd)


def read_csv(path):
    if not Path(path).exists():
        return []
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def fnum(s):
    try:
        return float(s)
    except (TypeError, ValueError):
        return None


def capacity_at(profile, direction, t):
    cap = profile.get(f"cap_{direction}_mbps")
    sched = profile.get("capacity_schedule")
    if sched and sched["direction"] == direction:
        period = sched.get("repeat_s")
        tt = t % period if period else t
        for ts, mbps in sched["steps"]:
            if tt + 1e-9 >= ts:
                cap = mbps
    return cap


def avg_capacity(profile, t_from, t_to, direction="down", step=0.01):
    if not profile.get(f"cap_{direction}_mbps") and not profile.get("capacity_schedule"):
        return None
    n = int((t_to - t_from) / step)
    return sum(capacity_at(profile, direction, t_from + (i + 0.5) * step) for i in range(n)) / n


def linear_slope(xs, ys):
    if len(xs) < 3:
        return None
    mx, my = mean(xs), mean(ys)
    den = sum((x - mx) ** 2 for x in xs)
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / den if den else None


# ------------------------------------------------------------------------------- one run

def run_summary(run_dir, profile, meta):
    run_dir = Path(run_dir)
    client = json.loads((run_dir / "client.json").read_text()) if (run_dir / "client.json").exists() else {}
    warm = meta.get("warmup_s", 10)
    dur = meta["seconds"]
    win_s = dur - warm
    t0_ms = client.get("t0_epoch_us", 0) / 1000.0
    req_mbps = meta["bitrate_kbps"] / 1000.0
    out = {"run": run_dir.name, "arm": meta["arm"], "profile": meta["profile"], "bitrate_kbps": meta["bitrate_kbps"],
           "rep": meta.get("rep"), "window_s": [warm, dur], "valid": True, "notes": []}

    # --- frames
    frames = read_csv(run_dir / "frames.csv")
    w0, w1 = warm * 1e6, dur * 1e6
    delivered = [f for f in frames if f["result"] != "lost"]
    in_win = [f for f in delivered if w0 <= int(f["rx_done_us"]) < w1]
    if not in_win:
        out["valid"] = False
        out["notes"].append("no frames in the measured window")
        return out
    fmin = min(int(f["frame"]) for f in in_win)
    fmax = max(int(f["frame"]) for f in in_win)
    rng = [f for f in frames if fmin <= int(f["frame"]) <= fmax]
    total = fmax - fmin + 1
    lost = sum(1 for f in rng if f["result"] == "lost")
    failed = sum(1 for f in rng if f["result"] in ("send_fail", "recv_fail", "reject_non_idr"))
    ok = sorted((f for f in in_win if f["result"] == "ok"), key=lambda f: int(f["rx_done_us"]))
    ok_t = [int(f["rx_done_us"]) / 1000.0 for f in ok]
    gaps = [b - a for a, b in zip(ok_t, ok_t[1:])]
    # Stalls also count a missing head or tail of the window (stream died or started late).
    edge = []
    if ok_t:
        edge = [g for g in (ok_t[0] - warm * 1000.0, dur * 1000.0 - ok_t[-1]) if g > STALL_GAP_MS]
    stalls = [g for g in gaps if g > STALL_GAP_MS] + edge
    hl = [float(f["host_latency_ms"]) for f in ok if float(f["host_latency_ms"]) > 0]
    # Host (RTP, 90 kHz) seconds per client (WSL CLOCK_MONOTONIC_RAW) second; ~1.0 when sane.
    clock_ratio = None
    if len(ok) > 2:
        a_, b_ = ok[0], ok[-1]
        dc = (int(b_["rx_done_us"]) - int(a_["rx_done_us"])) / 1e6
        dr = ((int(b_["rtp_ts"]) - int(a_["rtp_ts"])) % 2**32) / 90000
        clock_ratio = dr / dc if dc > 0 else None
    mins = win_s / 60.0
    out.update({
        "delivered_fps": r(len(ok) / win_s),
        "frames_in_window": total,
        "frames_lost_network": lost,
        "frames_decode_failed": failed,
        "unrecoverable_loss_pct": r(100.0 * (lost + failed) / total, 4),
        "network_drop_pct": r(100.0 * lost / total, 4),
        "stall_count": len(stalls),
        "stalls_per_min": r(len(stalls) / mins),
        "stall_ms_total": r(sum(stalls), 1),
        "stall_ms_per_min": r(sum(stalls) / mins, 1),
        "longest_stall_ms": r(max(stalls), 1) if stalls else 0.0,
        "frame_interarrival_jitter_ms": r(statistics.pstdev(gaps), 3) if len(gaps) > 1 else None,
        "frame_interarrival_p99_ms": r(pct(gaps, 99), 2),
        "host_latency_median_ms": r(pct(hl, 50), 2),
        "host_latency_p95_ms": r(pct(hl, 95), 2),
        "idr_frames_received": sum(1 for f in ok if f["type"] == "I"),
        # Instrumented client (results/decodefail-20261129.md): frames with FEC-rebuilt shards, of those
        # P frames with inserted bytes (zero_run >= 16) and frames the decoder rejected. None for older clients.
        **fec_frame_counts(rng),
        "clock_ratio_host_per_client": r(clock_ratio, 5),
    })

    # --- per-second
    secs = [s for s in read_csv(run_dir / "seconds.csv") if int(s["t_s"]) > warm]
    rtts = [fnum(s["rtt_ms"]) for s in secs if fnum(s["rtt_ms"]) is not None]
    base = profile.get("rtt_ms", 0)
    exc = [x - base for x in rtts]
    def ssum(key):
        return sum(int(s[key]) for s in secs if s[key] not in ("", "-1"))
    n_s = len(secs) or 1
    wire = ssum("net_rx_bytes") * 8 / n_s / 1e6
    video = ssum("video_bytes") * 8 / n_s / 1e6
    good = ssum("goodput_bytes") * 8 / n_s / 1e6
    cap = avg_capacity(profile, warm, dur)
    out.update({
        "rtt_median_ms": r(pct(rtts, 50), 1),
        "excess_rtt_median_ms": r(pct(exc, 50), 1),
        "excess_rtt_p95_ms": r(pct(exc, 95), 1),
        "idr_requests": ssum("idr_requests"),
        "rfi_requests": ssum("rfi_requests"),
        "idr_requests_per_min": r(ssum("idr_requests") / mins, 2),
        "rfi_requests_per_min": r(ssum("rfi_requests") / mins, 2),
        "dr_idr_requests": ssum("dr_idr_requests"),
        "conn_poor_seconds": sum(1 for s in secs if s["conn_status"] == "1"),
        "wire_rx_mbps": r(wire, 3),
        "video_mbps": r(video, 3),
        "goodput_mbps": r(good, 3),
        "bitrate_ratio_requested": r(wire / req_mbps, 4),
        "capacity_avg_mbps": r(cap, 2),
        "goodput_ratio_capacity": r(good / cap, 4) if cap else None,
    })
    per_s = {int(s["t_s"]): int(s["net_rx_bytes"]) * 8 / 1e6 for s in read_csv(run_dir / "seconds.csv")
             if s["net_rx_bytes"] not in ("", "-1")}
    sched = profile.get("capacity_schedule")
    if sched and not sched.get("repeat_s"):  # P4: drop window and recovery
        steps = sched["steps"]
        t_drop, t_back = steps[1][0], steps[2][0]
        drop = [fnum(s["rtt_ms"]) - base for s in read_csv(run_dir / "seconds.csv")
                if t_drop < int(s["t_s"]) <= t_back and fnum(s["rtt_ms"]) is not None]
        rec = None
        for t in range(t_back + 1, dur - 1):
            if all(per_s.get(t + k, 0) >= 0.9 * req_mbps for k in range(3)):
                rec = t - t_back
                break
        out.update({"drop_excess_rtt_p95_ms": r(pct(drop, 95), 1),
                    "drop_excess_rtt_median_ms": r(pct(drop, 50), 1),
                    "recovery_to_90pct_s": rec})

    # per-second delivered video bitrate after capacity returns (P4 recovery vs the baseline's P1)
    if sched and not sched.get("repeat_s"):
        vps = {int(s["t_s"]): int(s["video_bytes"]) * 8 / 1e6 for s in read_csv(run_dir / "seconds.csv")
               if s["video_bytes"] not in ("", "-1")}
        t_back = sched["steps"][2][0]
        out["p4_back_s"] = t_back
        out["p4_video_mbps_after_back"] = [r(vps.get(t, 0.0), 3) for t in range(t_back + 1, dur + 1)]

    # --- ABR controller metrics (per-run CSV written by the fork, 1 row per 100 ms tick)
    out.update(abr_csv_metrics(run_dir, meta, t0_ms, warm, dur, profile))

    # --- bitrate changes (host log; rate-limited to 1 line/s, so it undercounts: see abr_*)
    changes = []
    tz = meta.get("win_utc_offset_min")
    slog = run_dir / "sunshine.log"
    if slog.exists() and tz is not None:
        for line in slog.read_text(errors="replace").splitlines():
            m, ts = ABR_LOG_RE.search(line), SUNSHINE_TS_RE.match(line)
            if m and ts:
                t_local = datetime.strptime(ts.group(1), "%Y-%m-%d %H:%M:%S.%f")
                t_utc = (t_local - timedelta(minutes=tz)).replace(tzinfo=timezone.utc).timestamp() * 1000
                rel = (t_utc - t0_ms) / 1000.0
                if warm <= rel < dur:
                    changes.append(rel)
    out["bitrate_change_log_lines"] = len(changes)
    if "abr_bitrate_changes" in out:
        # The metrics CSV has every change; the info log folds changes into 1 line per second.
        out["bitrate_changes"] = out["abr_bitrate_changes"]
        out["bitrate_changes_per_min"] = out["abr_bitrate_changes_per_min"]
        out["min_change_interval_s"] = out["abr_min_change_interval_s"]
    else:
        out["bitrate_changes"] = len(changes)
        out["bitrate_changes_per_min"] = r(len(changes) / mins, 2)
        out["min_change_interval_s"] = r(min((b - a for a, b in zip(changes, changes[1:])), default=None), 2)

    # --- host
    host = [h for h in read_csv(run_dir / "host.csv")
            if t0_ms + warm * 1000 <= float(h["epoch_ms"]) < t0_ms + dur * 1000]
    if host:
        cpu = [float(h["sunshine_cpu_pct"]) for h in host]
        ws = [float(h["sunshine_private_ws"]) / 2**20 for h in host]
        tt = [(float(h["epoch_ms"]) - t0_ms) / 1000 for h in host]
        nv = [float(h["nvenc_pct"]) for h in host if h["nvenc_pct"] not in ("", None)]
        slope = linear_slope(tt, ws)
        out.update({
            "sunshine_cpu_avg_pct": r(mean(cpu), 3),
            "sunshine_cpu_p95_pct": r(pct(cpu, 95), 3),
            "sunshine_private_ws_avg_mb": r(mean(ws), 2),
            "sunshine_private_ws_peak_mb": r(max(ws), 2),
            "sunshine_ws_growth_mb_per_30min": r(slope * 1800, 2) if slope is not None else None,
            "nvenc_util_avg_pct": r(mean(nv), 1),
            "system_cpu_avg_pct": r(mean([float(h["system_cpu_pct"]) for h in host]), 2),
            "host_samples": len(host),
            "sunshine_restarts": len({h["sunshine_pids"] for h in host}) - 1,
        })
    else:
        out["notes"].append("no host samples in window")
    # --- emulation health: a starved WSL VM delays the scheduler and the client's own clock.
    late = [fnum(x.get("sched_stall_max_ms")) for x in read_csv(run_dir / "seconds.csv")]
    late = [x for x in late if x is not None]
    sched_late = []
    for row in read_csv(run_dir / "impair.csv"):
        if row.get("t_actual_s"):
            sched_late.append((float(row["t_actual_s"]) - float(row["t_plan_s"])) * 1000)
    out["client_stall_max_ms"] = r(max(late), 1) if late else None
    out["scheduler_late_max_ms"] = r(max(sched_late), 1) if sched_late else None
    worst = max([x for x in (out["client_stall_max_ms"], out["scheduler_late_max_ms"]) if x is not None],
                default=0)
    if worst > meta.get("max_late_ms", 50):
        out["notes"].append(f"emulation stall: {worst:.0f} ms late (WSL VM starved?)")
        if not meta.get("functional"):
            out["valid"] = False
    q = meta.get("quiet")
    if q:
        out["prerun_system_cpu_pct"] = q.get("avg")
        out["idle_sunshine_private_ws_mb"] = r(q.get("sunshine_ws", 0) / 2**20, 2)
        if q.get("avg") is not None and q["avg"] > meta.get("quiet_limit_pct", 5.0):
            out["notes"].append(f"background CPU {q['avg']:.1f}% > {meta.get('quiet_limit_pct', 5.0)}% before run")
            if not meta.get("functional"):
                out["valid"] = False
    if client.get("terminated_code") not in (None,):
        out["notes"].append(f"connection terminated early (code {client.get('terminated_code')})")
        out["valid"] = False
    return out


ABR_FILE_RE = re.compile(r"abr_(\d+)_(\d{12,})\.csv$")


def fec_frame_counts(frames):
    if not frames or "fec_shards" not in frames[0]:
        return {"fec_rebuilt_frames": None, "fec_corrupt_frames": None, "fec_rejected_frames": None}
    fec = [f for f in frames if f["result"] != "lost" and int(f.get("fec_shards") or 0) > 0]
    corrupt = (sum(1 for f in fec if f["type"] == "P" and int(f.get("zero_run") or -1) >= 16)
               if "zero_run" in frames[0] else None)
    return {"fec_rebuilt_frames": len(fec), "fec_corrupt_frames": corrupt,
            "fec_rejected_frames": sum(1 for f in fec if f["result"] in ("send_fail", "recv_fail"))}


def abr_csv_metrics(run_dir, meta, t0_ms, warm, dur, profile):
    """Metrics from the fork's per-tick ABR CSV (abr-metrics.csv in the run directory).

    Time base: the CSV's t_ms counts from the session's first controller tick; the original file
    name (meta abr_metrics_file, abr_<session>_<unix ms at open>.csv, Windows clock) gives its
    epoch. The client's t0 is WSL's clock, which is stepped by up to ~1 s (README Known limits),
    so CSV times are aligned to stream time within about 1 s.
    """
    rows = read_csv(Path(run_dir) / "abr-metrics.csv")
    if not rows:
        return {}
    m = ABR_FILE_RE.search(meta.get("abr_metrics_file") or "")
    offset_s = (int(m.group(2)) - t0_ms) / 1000.0 if m and t0_ms else 0.0
    ticks = []
    for x in rows:
        try:
            ticks.append({"t": int(x["t_ms"]) / 1000.0 + offset_s, "br": int(x["bitrate_kbps"]),
                          "fec": int(x["fec_percentage"]), "bc": x["bitrate_changed"] == "1",
                          "fc": x["fec_changed"] == "1", "act": x["action"], "q": fnum(x["queue_delay_ms"]),
                          "lost": int(x["packets_lost"] or 0), "unrec": int(x["blocks_unrecoverable"] or 0),
                          "reasons": x["reasons"], "wire": int(x["wire_budget_kbps"])})
        except (KeyError, ValueError):
            continue
    if not ticks:
        return {}
    ceiling = ticks[0]["br"]  # B_max: the session starts there (warm-up), never exceeds it
    win = [k for k in ticks if warm <= k["t"] < dur]
    if not win:
        return {"abr_rows": len(ticks), "abr_csv_offset_s": r(offset_s, 2)}
    mins = (dur - warm) / 60.0
    ch = [k["t"] for k in win if k["bc"]]
    fch = [k["t"] for k in win if k["fc"]]
    gaps = [b - a for a, b in zip(ch, ch[1:])]
    max2 = max((sum(1 for u in ch if t <= u < t + 2.0) for t in ch), default=0)
    # Direction reversals of the applied bitrate (up then down or down then up): limit-cycle signal.
    seq, prev, rev, last_dir = [], None, 0, 0
    for k in win:
        if prev is not None and k["br"] != prev:
            d = 1 if k["br"] > prev else -1
            if last_dir and d != last_dir:
                rev += 1
            last_dir = d
        prev = k["br"]
    fec_bins = []
    for b0 in range(int(warm), int(dur), 10):
        v = [k["fec"] for k in win if b0 <= k["t"] < b0 + 10]
        fec_bins.append(r(mean(v), 1) if v else None)
    br_bins = []
    for b0 in range(int(warm), int(dur), 10):
        v = [k["br"] for k in win if b0 <= k["t"] < b0 + 10]
        br_bins.append(round(mean(v)) if v else None)
    reasons = {}
    for k in win:
        if k["act"] == "decrease":
            for rr in (k["reasons"] or "?").split("+"):
                reasons[rr] = reasons.get(rr, 0) + 1
    out = {
        "abr_rows": len(ticks),
        "abr_csv_offset_s": r(offset_s, 2),
        "abr_ceiling_kbps": ceiling,
        "abr_bitrate_changes": len(ch),
        "abr_bitrate_changes_per_min": r(len(ch) / mins, 2),
        "abr_min_change_interval_s": r(min(gaps), 2) if gaps else None,
        "abr_max_changes_in_2s": max2,
        "abr_reversals_per_min": r(rev / mins, 2),
        "abr_fec_changes": len(fch),
        "abr_fec_changes_per_min": r(len(fch) / mins, 2),
        "abr_time_at_ceiling_pct": r(100.0 * sum(1 for k in win if k["br"] >= ceiling) / len(win), 1),
        "abr_bitrate_min_kbps": min(k["br"] for k in win),
        "abr_bitrate_mean_kbps": round(mean([k["br"] for k in win])),
        "abr_fec_mean_pct": r(mean([k["fec"] for k in win]), 1),
        "abr_fec_min_pct": min(k["fec"] for k in win),
        "abr_fec_max_pct": max(k["fec"] for k in win),
        "abr_fec_by_10s": fec_bins,
        "abr_bitrate_by_10s": br_bins,
        "abr_decrease_reasons": reasons,
        "abr_packets_lost": sum(k["lost"] for k in win),
        "abr_blocks_unrecoverable": sum(k["unrec"] for k in win),
        "abr_queue_delay_p95_ms": r(pct([k["q"] for k in win if k["q"] is not None], 95), 1),
    }
    sched = profile.get("capacity_schedule")
    if sched and not sched.get("repeat_s"):  # P4: encoder-side view of the drop and recovery
        t_drop, t_back = sched["steps"][1][0], sched["steps"][2][0]
        first_cut = next((k["t"] for k in ticks if k["t"] >= t_drop and k["act"] == "decrease"), None)
        back = next((k["t"] for k in ticks if k["t"] >= t_back and k["br"] >= 0.9 * ceiling), None)
        out.update({
            "abr_p4_first_cut_after_drop_s": r(first_cut - t_drop, 2) if first_cut is not None else None,
            "abr_p4_min_bitrate_kbps": min((k["br"] for k in ticks if t_drop <= k["t"] < t_back), default=None),
            "abr_p4_encoder_back_to_90pct_s": r(back - t_back, 2) if back is not None else None,
        })
    return out


def p4_recovery_s(series, ref_mbps, need=3):
    """Seconds after capacity returns until delivered video bitrate is >= ref for `need` s in a row
    (series[i] = second t_back+1+i). None if it never recovers in the run."""
    if not series or not ref_mbps:
        return None
    for i in range(len(series) - need + 1):
        if all(v is not None and v >= ref_mbps for v in series[i:i + need]):
            return i + 1
    return None


def apply_p1_reference(summaries, base_arm, ref_mbps=None):
    """GOALS P4: recovery to >= 90% of the baseline's clean (P1) delivered bitrate. The reference is
    the median video_mbps of the base arm's valid P1 runs at the same requested bitrate (or
    `ref_mbps` when given). Adds recovery_to_90pct_p1_s to every P4 summary; returns {bitrate: ref}."""
    refs = {}
    for s in summaries:
        if s.get("profile") != "P4":
            continue
        br = s["bitrate_kbps"]
        if br not in refs:
            if ref_mbps:
                refs[br] = ref_mbps
            else:
                v = [x["video_mbps"] for x in summaries if x.get("valid") and x.get("arm") == base_arm
                     and x.get("profile") == "P1" and x.get("bitrate_kbps") == br and x.get("video_mbps")]
                refs[br] = statistics.median(v) if v else None
        if refs[br]:
            s["p1_reference_video_mbps"] = r(refs[br], 3)
            s["recovery_to_90pct_p1_s"] = p4_recovery_s(s.get("p4_video_mbps_after_back"), 0.9 * refs[br])
    return refs


# ------------------------------------------------------------------------------- statistics

def mann_whitney_p(a, b):
    """Two-sided Mann-Whitney U p-value (exact without ties, normal approximation with ties)."""
    n1, n2 = len(a), len(b)
    if not n1 or not n2:
        return None
    allv = sorted([(v, 0) for v in a] + [(v, 1) for v in b])
    ranks, i = {}, 0
    vals = [v for v, _ in allv]
    rank_of = []
    while i < len(vals):
        j = i
        while j + 1 < len(vals) and vals[j + 1] == vals[i]:
            j += 1
        for k in range(i, j + 1):
            rank_of.append((i + j) / 2 + 1)
        i = j + 1
    r1 = sum(rk for rk, (_, g) in zip(rank_of, allv) if g == 0)
    u1 = r1 - n1 * (n1 + 1) / 2
    ties = len(set(vals)) != len(vals)
    if not ties and n1 + n2 <= 30:
        # exact distribution of U via counting
        from functools import lru_cache

        @lru_cache(maxsize=None)
        def count(u, m, n):
            if u < 0:
                return 0
            if m == 0 or n == 0:
                return 1 if u == 0 else 0
            return count(u - n, m - 1, n) + count(u, m, n - 1)
        total = math.comb(n1 + n2, n1)
        umin = min(u1, n1 * n2 - u1)
        p = 2 * sum(count(u, n1, n2) for u in range(int(umin) + 1)) / total
        return min(1.0, p)
    mu = n1 * n2 / 2
    tcount = {}
    for v in vals:
        tcount[v] = tcount.get(v, 0) + 1
    n = n1 + n2
    sigma = math.sqrt(n1 * n2 / 12 * ((n + 1) - sum(t**3 - t for t in tcount.values()) / (n * (n - 1))))
    if sigma == 0:
        return 1.0
    z = (abs(u1 - mu) - 0.5) / sigma
    return min(1.0, math.erfc(z / math.sqrt(2)))


# Metrics in the report, with the direction that counts as better.
METRICS = [
    ("delivered_fps", "Delivered fps", "higher"),
    ("unrecoverable_loss_pct", "Unrecoverable frame loss %", "lower"),
    ("stall_count", "Stalls", "lower"),
    ("stall_ms_per_min", "Stall ms/min", "lower"),
    ("idr_requests", "IDR requests", "lower"),
    ("fec_rebuilt_frames", "Frames with FEC-rebuilt shards", None),
    ("fec_corrupt_frames", "  of those corrupt (zero_run >= 16)", "lower"),
    ("fec_rejected_frames", "  of those rejected by the decoder", "lower"),
    ("rfi_requests", "RFI requests", "lower"),
    ("host_latency_median_ms", "Host latency median ms", "lower"),
    ("host_latency_p95_ms", "Host latency p95 ms", "lower"),
    ("excess_rtt_median_ms", "Excess RTT median ms", "lower"),
    ("excess_rtt_p95_ms", "Excess RTT p95 ms", "lower"),
    ("frame_interarrival_jitter_ms", "Frame inter-arrival jitter ms", "lower"),
    ("wire_rx_mbps", "Delivered bitrate (wire) Mbps", "higher"),
    ("bitrate_ratio_requested", "Delivered / requested", "higher"),
    ("goodput_mbps", "Goodput (decoded video) Mbps", "higher"),
    ("goodput_ratio_capacity", "Goodput / capacity", "higher"),
    ("bitrate_changes_per_min", "Bitrate changes/min", "lower"),
    ("drop_excess_rtt_p95_ms", "P4 drop: excess RTT p95 ms", "lower"),
    ("recovery_to_90pct_s", "P4 wire >= 90% of requested s", "lower"),
    ("recovery_to_90pct_p1_s", "P4 recovery to 90% of base P1 video s", "lower"),
    ("video_mbps", "Delivered video bitrate Mbps", "higher"),
    ("abr_bitrate_changes_per_min", "ABR bitrate changes/min (CSV)", "lower"),
    ("abr_min_change_interval_s", "ABR min interval between changes s", "higher"),
    ("abr_max_changes_in_2s", "ABR max changes in any 2 s", "lower"),
    ("abr_reversals_per_min", "ABR direction reversals/min", "lower"),
    ("abr_fec_changes_per_min", "ABR FEC changes/min", None),
    ("abr_time_at_ceiling_pct", "ABR time at ceiling %", None),
    ("abr_bitrate_min_kbps", "ABR min bitrate kbps", None),
    ("abr_bitrate_mean_kbps", "ABR mean bitrate kbps", None),
    ("abr_fec_mean_pct", "ABR FEC mean %", None),
    ("abr_p4_first_cut_after_drop_s", "ABR P4 first cut after drop s", None),
    ("abr_p4_encoder_back_to_90pct_s", "ABR P4 encoder back to 90% of ceiling s", None),
    ("sunshine_cpu_avg_pct", "Sunshine CPU avg % (12 thr)", "lower"),
    ("sunshine_cpu_p95_pct", "Sunshine CPU p95 %", "lower"),
    ("sunshine_private_ws_avg_mb", "Private WS avg MB", "lower"),
    ("sunshine_private_ws_peak_mb", "Private WS peak MB", "lower"),
    ("nvenc_util_avg_pct", "NVENC util avg %", None),
    ("system_cpu_avg_pct", "System CPU during run %", None),
    ("prerun_system_cpu_pct", "Pre-run background CPU %", None),
    ("idle_sunshine_private_ws_mb", "Idle Sunshine private WS MB", "lower"),
]


def aggregate(summaries):
    """{(profile, bitrate, arm): {metric: {median,min,max,n,values}}} over valid runs."""
    groups = {}
    for s in summaries:
        if not s.get("valid"):
            continue
        groups.setdefault((s["profile"], s["bitrate_kbps"], s["arm"]), []).append(s)
    agg = {}
    for key, runs in groups.items():
        m = {}
        for name, _, _ in METRICS:
            vals = [x[name] for x in runs if x.get(name) is not None]
            if vals:
                m[name] = {"median": r(statistics.median(vals), 4), "min": min(vals), "max": max(vals),
                           "n": len(vals), "values": vals}
        agg[key] = m
    return agg


def compare(base, other, direction):
    """GOALS rule: a win needs a better median and non-overlapping ranges (or MWU p<0.05, n>=5)."""
    if not base or not other or direction is None:
        return ""
    better = (other["median"] > base["median"]) if direction == "higher" else (other["median"] < base["median"])
    worse = (other["median"] < base["median"]) if direction == "higher" else (other["median"] > base["median"])
    disjoint = other["min"] > base["max"] or other["max"] < base["min"]
    sig = disjoint
    note = ""
    if len(base["values"]) >= 5 and len(other["values"]) >= 5:
        p = mann_whitney_p(base["values"], other["values"])
        sig = sig or (p is not None and p < 0.05)
        note = f" p={p:.3f}" if p is not None else ""
    if better and sig:
        return "win" + note
    if worse and sig:
        return "loss" + note
    return "no difference" + note


def fmt(m):
    if not m:
        return "–"
    def f(x):
        return f"{x:.3g}" if isinstance(x, float) and abs(x) < 1000 else (f"{x:.0f}" if isinstance(x, float) else str(x))
    if m["min"] == m["max"]:
        return f(m["median"])
    return f"{f(m['median'])} [{f(m['min'])}–{f(m['max'])}]"


def _sig(a, b):
    """(disjoint ranges or MWU p<0.05 with >=5 runs each, p or None)."""
    disjoint = a["min"] > b["max"] or a["max"] < b["min"]
    p = None
    if len(a["values"]) >= 5 and len(b["values"]) >= 5:
        p = mann_whitney_p(a["values"], b["values"])
    return disjoint or (p is not None and p < 0.05), p


def _verdict_limit(base, test, limit_fn, direction):
    """No-regression target: test median must satisfy test <= limit (lower) or >= limit (higher),
    limit = limit_fn(base median). Met when the median satisfies it; not met when it misses and the
    arms differ significantly (GOALS rule); inconclusive when it misses within run-to-run noise."""
    lim = limit_fn(base["median"])
    ok = test["median"] <= lim if direction == "lower" else test["median"] >= lim
    sig, p = _sig(base, test)
    if ok:
        return "met", p, lim
    return ("not met" if sig else "inconclusive"), p, lim


def _verdict_improve(base, test, factor):
    """Improvement target 'at least X% lower': test median <= factor * base median, and the arms
    differ by the GOALS rule (better median, disjoint ranges or MWU p<0.05 with >=5 runs)."""
    lim = factor * base["median"]
    sig, p = _sig(base, test)
    if base["median"] == 0 and test["median"] == 0:
        return "inconclusive (both 0)", p, lim
    if test["median"] <= lim and test["median"] < base["median"]:
        return ("met" if sig else "inconclusive"), p, lim
    return "not met", p, lim


def goals_table(agg, summaries, base, test, bitrate=20000):
    """Rows (area, target, metric, base, test, verdict, p) for every GOALS target this session covers."""
    rows = []

    def g(prof, metric, arm, br=bitrate):
        return agg.get((prof, br, arm), {}).get(metric)

    def add(area, target, prof, metric, kind, arg, br=bitrate):
        b, t = g(prof, metric, base, br), g(prof, metric, test, br)
        if not b or not t:
            rows.append((area, target, f"{prof} {metric}", fmt(b), fmt(t), "no data", None))
            return
        if kind == "improve":
            v, p, lim = _verdict_improve(b, t, arg)
        else:
            v, p, lim = _verdict_limit(b, t, arg, kind)
        rows.append((area, target, f"{prof}@{br // 1000}M {metric}", fmt(b), fmt(t), v, p))

    for prof in ("P0", "P1"):
        for br in sorted({k[1] for k in agg if k[0] == prof}):
            add(prof, "fps >= base -0.5%", prof, "delivered_fps", "higher", lambda x: x * 0.995, br)
            add(prof, "delivered video bitrate >= 98% of base", prof, "video_mbps", "higher", lambda x: x * 0.98, br)
            add(prof, "host latency median <= base +0.3 ms", prof, "host_latency_median_ms", "lower",
                lambda x: x + 0.3, br)
            add(prof, "no extra stalls", prof, "stall_count", "lower", lambda x: x, br)
    add("P2", "stall ms/min >= 30% lower", "P2", "stall_ms_per_min", "improve", 0.7)
    add("P2", "fps >= base", "P2", "delivered_fps", "higher", lambda x: x)
    for prof in ("P3", "P5"):
        add(prof, "stall ms/min >= 50% lower", prof, "stall_ms_per_min", "improve", 0.5)
        add(prof, "unrecoverable loss >= 50% lower", prof, "unrecoverable_loss_pct", "improve", 0.5)
    add("P4", "p95 excess RTT during drop <= 50% of base", "P4", "drop_excess_rtt_p95_ms", "improve", 0.5)
    add("P4", "stall ms/min >= 50% lower", "P4", "stall_ms_per_min", "improve", 0.5)
    # Recovery is absolute: <= 5 s to >= 90% of the baseline's P1 delivered video bitrate.
    t = g("P4", "recovery_to_90pct_p1_s", test)
    runs = [x for x in summaries if x.get("valid") and x.get("arm") == test and x.get("profile") == "P4"
            and x.get("bitrate_kbps") == bitrate]
    if runs:
        rec = [x.get("recovery_to_90pct_p1_s") for x in runs]
        never = sum(1 for v in rec if v is None)
        worst = max((v for v in rec if v is not None), default=None)
        ok = never == 0 and worst is not None and worst <= 5
        bt = g("P4", "recovery_to_90pct_p1_s", base)
        rows.append(("P4", "back to >= 90% of base P1 video bitrate within 5 s", "P4 recovery_to_90pct_p1_s",
                     fmt(bt) + (f" ({sum(1 for x in summaries if x.get('valid') and x.get('arm') == base and x.get('profile') == 'P4' and x.get('recovery_to_90pct_p1_s') is None)} never)"),
                     fmt(t) + (f" ({never} never)" if never else ""),
                     "met (every run)" if ok else ("not met" if runs else "no data"), None))
    # Stability, steady profiles (constant parameters): at most 1 change per 2 s, no limit cycles.
    for prof in ("P0", "P1", "P2", "P3"):
        for br in sorted({k[1] for k in agg if k[0] == prof}):
            mx = g(prof, "abr_max_changes_in_2s", test, br)
            if not mx:
                continue
            ok = mx["max"] <= 1
            rows.append(("Stability", "<= 1 bitrate change per 2 s", f"{prof}@{br // 1000}M abr_max_changes_in_2s",
                         "0 (fixed)", fmt(mx), "met" if ok else "not met", None))
            rv = g(prof, "abr_reversals_per_min", test, br)
            rows.append(("Stability", "no limit cycles (reversals/min, see FEC/bitrate series)",
                         f"{prof}@{br // 1000}M abr_reversals_per_min", "0 (fixed)", fmt(rv),
                         "see text" if rv and rv["median"] > 0 else "met", None))
    # Host resources over every profile at the base bitrate.
    for metric, target, lim in (("sunshine_cpu_avg_pct", "CPU avg <= base +0.5 pp", lambda x: x + 0.5),
                                ("sunshine_private_ws_avg_mb", "private WS <= base +10 MB", lambda x: x + 10)):
        for prof in sorted({k[0] for k in agg}):
            add("CPU" if "cpu" in metric else "RAM", target, prof, metric, "lower", lim)
    return rows


def goals_markdown(rows, base, test):
    lines = [f"| Area | Target | Metric | {base} median [min–max] | {test} median [min–max] | Verdict | p |",
             "|---|---|---|---|---|---|---|"]
    for area, target, metric, b, t, v, p in rows:
        lines.append(f"| {area} | {target} | `{metric}` | {b} | {t} | {v} | {'' if p is None else f'{p:.3f}'} |")
    return "\n".join(lines)


def report(session_dir, summaries, session_meta, arms, p1_ref_mbps=None):
    refs = apply_p1_reference(summaries, arms[0], p1_ref_mbps)
    agg = aggregate(summaries)
    keys = sorted({(s["profile"], s["bitrate_kbps"]) for s in summaries})
    lines = [f"# Sunshine-NOAH bench: {session_meta.get('session')}", ""]
    lines += [f"- Date: {session_meta.get('date')}",
              f"- Arms: " + ", ".join(f"`{a}` ({session_meta.get('arm_identity', {}).get(a, '?')})" for a in arms),
              f"- Profiles: {', '.join(session_meta.get('profiles', []))}; reps {session_meta.get('reps')}; "
              f"{session_meta.get('seconds')} s per run, first {session_meta.get('warmup_s')} s discarded",
              f"- Stream: {session_meta.get('stream')}",
              f"- Workload: {session_meta.get('workload')}",
              f"- Client: noah-bench-client, moonlight-common-c f900dd47 (moonlight-qt v6.2.0 pin)",
              f"- Runs: {len(summaries)} total, {sum(1 for s in summaries if s.get('valid'))} valid",
              "", "Values are median [min–max] over valid runs. "
              "Comparisons follow noah/GOALS.md (better median and non-overlapping ranges, or Mann-Whitney "
              "p < 0.05 with 5+ runs per arm).", ""]
    for prof, br in keys:
        lines += [f"## {prof} at {br // 1000} Mbps", ""]
        hdr = "| Metric | " + " | ".join(arms) + (" | " + " | ".join(f"{a} vs {arms[0]}" for a in arms[1:]) if len(arms) > 1 else "") + " |"
        lines += [hdr, "|" + "---|" * (1 + len(arms) + max(0, len(arms) - 1))]
        for name, label, direction in METRICS:
            cells = [agg.get((prof, br, a), {}).get(name) for a in arms]
            if not any(cells):
                continue
            row = f"| {label} | " + " | ".join(fmt(c) for c in cells)
            if len(arms) > 1:
                row += " | " + " | ".join(compare(cells[0], c, direction) for c in cells[1:])
            lines.append(row + " |")
        for a in arms:
            series = [x for x in summaries if x.get("valid") and x["arm"] == a and x["profile"] == prof
                      and x["bitrate_kbps"] == br and x.get("abr_fec_by_10s")]
            if series:
                def med_bins(key):
                    cols = list(zip(*[x[key] for x in series]))
                    return ", ".join("–" if not [v for v in c if v is not None] else
                                     f"{statistics.median([v for v in c if v is not None]):.0f}" for c in cols)
                lines += ["", f"`{a}` per 10 s from t = {series[0]['window_s'][0]} s (median of {len(series)} runs): "
                          f"FEC % {med_bins('abr_fec_by_10s')}; encoder kbps {med_bins('abr_bitrate_by_10s')}"]
        bad = [s for s in summaries if s["profile"] == prof and s["bitrate_kbps"] == br and not s.get("valid")]
        if bad:
            lines += ["", "Discarded: " + "; ".join(f"{s['run']} ({', '.join(s['notes'])})" for s in bad)]
        lines.append("")
    if refs:
        lines += ["P4 recovery reference (90% of it is the threshold): " + ", ".join(
            f"{br // 1000} Mbps: base P1 video {v:.3f} Mbps" if v else f"{br // 1000} Mbps: no base P1 run"
            for br, v in refs.items()), ""]
    for t in arms[1:]:
        if t == "stock":
            continue
        lines += [f"## GOALS targets: `{t}` against `{arms[0]}`", "", goals_markdown(goals_table(agg, summaries, arms[0], t),
                                                                                      arms[0], t), ""]
    text = "\n".join(lines) + "\n"
    Path(session_dir, "report.md").write_text(text)
    Path(session_dir, "aggregate.json").write_text(json.dumps(
        {f"{k[0]}|{k[1]}|{k[2]}": v for k, v in agg.items()}, indent=1))
    return text
