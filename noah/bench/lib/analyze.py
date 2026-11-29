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

    # --- bitrate changes (host log)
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
    ("recovery_to_90pct_s", "P4 recovery to 90% s", "lower"),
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


def report(session_dir, summaries, session_meta, arms):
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
        bad = [s for s in summaries if s["profile"] == prof and s["bitrate_kbps"] == br and not s.get("valid")]
        if bad:
            lines += ["", "Discarded: " + "; ".join(f"{s['run']} ({', '.join(s['notes'])})" for s in bad)]
        lines.append("")
    text = "\n".join(lines) + "\n"
    Path(session_dir, "report.md").write_text(text)
    Path(session_dir, "aggregate.json").write_text(json.dumps(
        {f"{k[0]}|{k[1]}|{k[2]}": v for k, v in agg.items()}, indent=1))
    return text
