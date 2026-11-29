#!/usr/bin/env python3
"""Sunshine-NOAH bench impairment controller (run as root in the gaming PC's WSL).

    impair.py plan  PROFILE.json [--duration 100]            print the event plan (no changes)
    impair.py apply PROFILE.json                             set the t=0 state and exit
    impair.py run   PROFILE.json --t0-file F --duration S --log impair.csv
    impair.py clear                                          remove all bench qdiscs

The path is built by bench-net.sh. Each direction crosses two netem stages, in this order:

  down: link (bh0) -> wifi (br1)        up: wifi (bc0) -> link (br0)

  link: capacity (netem rate) with a tail-drop queue sized in ms of the current capacity.
      This is the bottleneck (the Mesh/WAN path or the contended Wi-Fi), where bufferbloat
      builds up.
  wifi: the client's Wi-Fi hop. Base one-way delay (RTT/2), jitter (down only: profile jitter
      is an RTT quantity measured with ping, so it is applied once), random loss, the loss of
      the time-domain Gilbert-Elliott model, and delay spikes (down only, see below). A
      10 Gbit/s netem rate keeps packets in FIFO order. A spike holds packets and then
      releases them at that rate, as an access point does after the client returns to its
      channel, so a spike does not turn into a long drain behind the capacity limit.

Everything time-varying is planned up front from the profile seed, relative to t=0 (stream
start, read from --t0-file), so two runs of a profile see the same impairment timeline.
Every netem qdisc gets a seed (tc 6.18 `seed`, kernel TCA_NETEM_PRNG_SEED), derived from the
profile seed, the stage and the change index, so its per-packet randomness is reproducible.

Loss bursts are modelled as a two-state Gilbert-Elliott chain in *time* (exponential sojourns
in a good and a bad state, per-packet loss probability per state), not netem's per-packet
gemodel. With per-packet bursts, a sender that lowers its bitrate would see each burst
stretched over more time, so the profile would penalize the arm under test. Time-domain
bursts are the same for both arms.
"""
import argparse
import csv
import json
import math
import os
import random
import subprocess
import sys
import time

TC = os.environ.get("TC", "/opt/noah-bench/iproute2/sbin/tc")
TC_LIB_DIR = os.environ.get("TC_LIB_DIR", "/opt/noah-bench/tc-dist")
PKT_BYTES = 1300  # queue limits are computed for MTU-sized packets (Mesh MTU 1300)
STAGES = {  # (direction, stage) -> (netns or None, device)
    ("down", "link"): (None, "bh0"),
    ("down", "wifi"): ("bench-r", "br1"),
    ("up", "wifi"): ("bench-c", "bc0"),
    ("up", "link"): ("bench-r", "br0"),
}


def log(msg):
    print(time.strftime("%H:%M:%S ") + msg, file=sys.stderr, flush=True)


def seed_for(base, *parts):
    """Deterministic 63-bit seed from the profile seed and a label."""
    h = base & 0xFFFFFFFFFFFF
    for p in parts:
        for ch in str(p):
            h = (h * 1000003 + ord(ch)) & 0x7FFFFFFFFFFFFFFF
    return h or 1


# ---------------------------------------------------------------------------- distributions

def write_mix_dist(name, normal_sigma_ms, spike_frac, spike_min_ms, spike_max_ms, scale_ms):
    """Write a netem distribution table for "normal jitter plus a fraction of +spike" delays.

    netem draws delay = mu + jitter * table[i] / 8192, i uniform. The table holds 4096
    quantiles of the mixture, computed from a fixed-seed sample so the file is reproducible.
    Values are in units of scale_ms (the jitter value passed to netem).
    """
    rng = random.Random(20261128)
    n = 400000
    xs = []
    for _ in range(n):
        x = rng.gauss(0.0, normal_sigma_ms)
        if rng.random() < spike_frac:
            x += rng.uniform(spike_min_ms, spike_max_ms)
        xs.append(x)
    xs.sort()
    size = 4096  # as netem's own tables; 16384 entries exceed the netlink attribute bound
    vals = []
    for i in range(size):
        q = xs[min(n - 1, int((i + 0.5) / size * n))]
        v = int(round(q / scale_ms * 8192))
        if not -32768 <= v <= 32767:
            raise SystemExit(f"{name}: value {q} ms does not fit with scale {scale_ms} ms")
        vals.append(v)
    os.makedirs(TC_LIB_DIR, exist_ok=True)
    path = os.path.join(TC_LIB_DIR, name + ".dist")
    with open(path + ".tmp", "w") as f:
        f.write(f"# {name}: N(0,{normal_sigma_ms}) + {spike_frac:.3f} x U({spike_min_ms},{spike_max_ms}) ms,"
                f" units of {scale_ms} ms / 8192\n")
        for i in range(0, size, 8):
            f.write(" ".join(str(v) for v in vals[i:i + 8]) + "\n")
    os.replace(path + ".tmp", path)
    return path


def ensure_dists(profile):
    os.makedirs(TC_LIB_DIR, exist_ok=True)
    normal = os.path.join(TC_LIB_DIR, "normal.dist")
    if not os.path.exists(normal):
        for cand in ("/usr/lib/x86_64-linux-gnu/tc/normal.dist", "/usr/lib/tc/normal.dist"):
            if os.path.exists(cand):
                with open(cand) as src, open(normal, "w") as dst:
                    dst.write(src.read())
                break
    j = profile.get("jitter")
    if j and j.get("dist") == "mix":
        write_mix_dist(j["dist_name"], j["sigma_ms"], j["spike_frac"], j["spike_min_ms"], j["spike_max_ms"],
                       j["scale_ms"])


# ---------------------------------------------------------------------------- planning

def ge_episodes(ge, seed, duration_s):
    """Bad-state intervals [(start_s, end_s)] of the time-domain Gilbert-Elliott chain."""
    rng = random.Random(seed_for(seed, "ge"))
    t = rng.expovariate(1000.0 / ge["mean_good_ms"])  # start in the good state
    out = []
    while t < duration_s:
        bad = rng.expovariate(1000.0 / ge["mean_bad_ms"])
        bad = min(max(bad, ge.get("min_bad_ms", 0) / 1000.0), ge.get("max_bad_ms", 1e9) / 1000.0)
        out.append((t, min(t + bad, duration_s)))
        t += bad + rng.expovariate(1000.0 / ge["mean_good_ms"])
    return out


def spike_windows(sp, seed, duration_s):
    """Delay-spike windows [(start_s, end_s, extra_ms)]; one draw per window_ms window."""
    rng = random.Random(seed_for(seed, "spikes"))
    w = sp["window_ms"] / 1000.0
    out = []
    for k in range(int(math.ceil(duration_s / w))):
        hit = rng.random() < sp["prob"]
        extra = rng.uniform(sp["min_ms"], sp["max_ms"])
        if hit:
            if out and abs(out[-1][1] - k * w) < 1e-9 and out[-1][2] == round(extra, 1):
                out[-1] = (out[-1][0], (k + 1) * w, out[-1][2])
            else:
                out.append((k * w, (k + 1) * w, round(extra, 1)))
    return out


def capacity_at(profile, direction, t):
    cap = profile.get(f"cap_{direction}_mbps")
    sched = profile.get("capacity_schedule")
    if sched and sched["direction"] == direction:
        steps = sched["steps"]  # [[t_s, mbps], ...], piecewise constant
        period = sched.get("repeat_s")
        tt = t % period if period else t
        for ts, mbps in steps:
            if tt + 1e-9 >= ts:
                cap = mbps
    return cap


def stage_wifi(profile, direction, ge_bad, extra_ms, seed):
    rtt = profile.get("rtt_ms", 0)
    j = profile.get("jitter")
    loss = profile.get("loss_random_pct", 0.0)
    ge = profile.get("ge")
    if ge:
        loss = ge["bad_loss_pct"] if ge_bad else ge.get("good_loss_pct", 0.0)
    if not rtt and not j and not loss and not extra_ms:
        return None
    args = ["delay", f"{rtt / 2 + extra_ms:.3f}ms"]
    if j and j.get("direction", "down") == direction:
        if j.get("dist") == "mix":
            args += [f"{j['scale_ms']}ms", "distribution", j["dist_name"]]
        else:
            args += [f"{j['sigma_ms']}ms", "distribution", "normal"]
    if loss:
        args += ["loss", "random", f"{loss}%"]
    args += ["rate", "10gbit", "limit", "100000", "seed", str(seed)]
    return args


def stage_link(profile, direction, t, seed):
    cap = capacity_at(profile, direction, t)
    if not cap:
        return None
    queue_ms = profile.get("queue_ms", 100)
    limit = math.ceil(cap * 1e6 / 8 * queue_ms / 1000 / PKT_BYTES)
    return ["rate", f"{cap}mbit", "limit", str(max(limit, 16)), "seed", str(seed)]


def change_points(profile, direction, duration_s):
    pts = {0.0}
    sched = profile.get("capacity_schedule")
    if sched and sched["direction"] == direction:
        period = sched.get("repeat_s")
        starts = [ts for ts, _ in sched["steps"]]
        if period:
            n = 0
            while n * period < duration_s:
                pts.update(n * period + ts for ts in starts)
                n += 1
        else:
            pts.update(starts)
    return pts


def plan(profile, duration_s):
    """Return [(t_s, direction, stage, netem_args or None)] sorted by time."""
    seed = profile["seed"]
    eps = ge_episodes(profile["ge"], seed, duration_s) if profile.get("ge") else []
    spikes = spike_windows(profile["spikes"], seed, duration_s) if profile.get("spikes") else []
    events = []
    counters = {}

    def add(t, d, s, args):
        k = counters.get((d, s), 0)
        counters[(d, s)] = k + 1
        if args is not None and "seed" in args:
            args = args[:-1] + [str(seed_for(seed, d, s, k))]
        events.append((round(t, 4), d, s, args))

    def emit(d, stage, pts, args_at):
        last = None
        for t in sorted(p for p in pts if p < duration_s):
            args = args_at(t)
            key = tuple(args[:-1]) if args else None
            if key != last:
                add(t, d, stage, args)
                last = key

    sp_dir = profile["spikes"].get("direction", "down") if profile.get("spikes") else None
    for d in ("down", "up"):
        # wifi: GE transitions (shared by both directions) and this direction's spike windows
        my_spikes = spikes if sp_dir == d else []
        pts = {0.0}
        for a, b in eps:
            pts.update((a, b))
        for a, b, _ in my_spikes:
            pts.update((a, b))
        emit(d, "wifi", pts, lambda t, my_spikes=my_spikes, d=d: stage_wifi(
            profile, d, any(a - 1e-9 <= t < b - 1e-9 for a, b in eps),
            next((e for a, b, e in my_spikes if a - 1e-9 <= t < b - 1e-9), 0), 0))
        # link: capacity schedule
        emit(d, "link", change_points(profile, d, duration_s), lambda t, d=d: stage_link(profile, d, t, 0))
    events.sort(key=lambda e: (e[0], e[1], e[2]))
    return events, eps, spikes


# ---------------------------------------------------------------------------- execution

class Batch:
    """One persistent `tc -batch -` per network namespace."""

    def __init__(self):
        self.procs = {}

    def send(self, ns, line):
        p = self.procs.get(ns)
        if p is None:
            cmd = [TC] + (["-n", ns] if ns else []) + ["-force", "-batch", "-"]
            env = dict(os.environ, TC_LIB_DIR=TC_LIB_DIR)
            p = subprocess.Popen(cmd, stdin=subprocess.PIPE, text=True, env=env)
            self.procs[ns] = p
        p.stdin.write(line + "\n")
        p.stdin.flush()

    def close(self):
        for p in self.procs.values():
            p.stdin.close()
            p.wait(timeout=10)


def tc(ns, *args, check=True):
    cmd = [TC] + (["-n", ns] if ns else []) + list(args)
    return subprocess.run(cmd, check=check, env=dict(os.environ, TC_LIB_DIR=TC_LIB_DIR),
                          capture_output=True, text=True)


def set_stage(direction, stage, args, batch=None, present=None):
    ns, dev = STAGES[(direction, stage)]
    if args is None:
        line = f"qdisc del dev {dev} root"
        if present is not None and not present.get(dev):
            return line
        if present is not None:
            present[dev] = False
    else:
        verb = "change" if present is not None and present.get(dev) else "replace"
        line = f"qdisc {verb} dev {dev} root netem " + " ".join(args)
        if present is not None:
            present[dev] = True
    if batch:
        batch.send(ns, line)
    else:
        tc(ns, *line.split(), check=args is not None)
    return line


def clear():
    for (ns, dev) in STAGES.values():
        tc(ns, "qdisc", "del", "dev", dev, "root", check=False)


def load(path):
    with open(path) as f:
        return json.load(f)


def cmd_plan(a):
    prof = load(a.profile)
    events, eps, spikes = plan(prof, a.duration)
    w = csv.writer(sys.stdout)
    w.writerow(["t_s", "direction", "stage", "netem"])
    for t, d, s, args in events:
        w.writerow([t, d, s, " ".join(args) if args else "none"])
    bad = sum(b - a for a, b in eps)
    log(f"{prof['id']}: {len(events)} events; GE bad {len(eps)} episodes, {bad:.2f} s "
        f"({100 * bad / a.duration:.2f}%); spikes {len(spikes)} windows")


def cmd_apply(a):
    prof = load(a.profile)
    ensure_dists(prof)
    clear()
    events, _, _ = plan(prof, 1.0)
    for t, d, s, args in events:
        if t == 0.0:
            set_stage(d, s, args)
    log(f"applied t=0 state of {prof['id']}")


def cmd_run(a):
    prof = load(a.profile)
    ensure_dists(prof)
    events, eps, spikes = plan(prof, a.duration)
    clear()
    present = {}
    batch = Batch()
    out = open(a.log, "w", newline="")
    w = csv.writer(out)
    w.writerow(["t_plan_s", "t_actual_s", "epoch_ms", "direction", "stage", "command"])
    i = 0
    while i < len(events) and events[i][0] == 0.0:  # pre-stream state
        t, d, s, args = events[i]
        line = set_stage(d, s, args, batch, present)
        w.writerow([t, "", int(time.time() * 1000), d, s, line])
        i += 1
    out.flush()
    deadline = time.monotonic() + a.wait
    while not os.path.exists(a.t0_file):
        if time.monotonic() > deadline:
            log("no stream start; giving up")
            batch.close()
            clear()
            return 1
        time.sleep(0.005)
    # stream_start holds "<epoch us> <CLOCK_MONOTONIC us>". WSL steps CLOCK_REALTIME by up to
    # ~1 s every ~32 s (measured 2026-11-28), so scheduling uses CLOCK_MONOTONIC only.
    with open(a.t0_file) as f:
        t0 = int(f.read().split()[1]) / 1e6
    log(f"{prof['id']}: t0(mono)={t0:.3f}, {len(events) - i} scheduled events")
    late = []
    for t, d, s, args in events[i:]:
        target = t0 + t
        while True:
            now = time.monotonic()
            if now >= target:
                break
            time.sleep(min(target - now, 0.05) if target - now > 0.002 else 0)
        line = set_stage(d, s, args, batch, present)
        now = time.monotonic()
        late.append((now - target) * 1000)
        w.writerow([t, f"{now - t0:.4f}", int(time.time() * 1000), d, s, line])
    end = t0 + a.duration
    while time.monotonic() < end:
        time.sleep(0.05)
    batch.close()
    out.close()
    if late:
        late.sort()
        log(f"schedule lateness ms: median {late[len(late) // 2]:.2f}, max {late[-1]:.2f}")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("plan")
    s.add_argument("profile")
    s.add_argument("--duration", type=float, default=100)
    s = sub.add_parser("apply")
    s.add_argument("profile")
    s = sub.add_parser("run")
    s.add_argument("profile")
    s.add_argument("--t0-file", required=True)
    s.add_argument("--duration", type=float, required=True)
    s.add_argument("--log", required=True)
    s.add_argument("--wait", type=float, default=60, help="seconds to wait for the stream start")
    sub.add_parser("clear")
    a = p.parse_args()
    if a.cmd == "plan":
        return cmd_plan(a)
    if a.cmd == "apply":
        return cmd_apply(a)
    if a.cmd == "run":
        return cmd_run(a)
    clear()
    return 0


if __name__ == "__main__":
    sys.exit(main() or 0)
