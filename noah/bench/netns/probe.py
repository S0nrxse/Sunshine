#!/usr/bin/env python3
"""Network-level check of an impairment profile, without Sunshine (run as root in WSL).

    probe.py PROFILE.json [--seconds 60] [--mbps 20] [--size 1250] [--out DIR]

Applies the profile with impair.py (t=0 = probe start), sends a paced UDP stream from the root
namespace (10.99.0.1) to the client namespace (10.99.1.2) over the down path, and pings the
up+down path every 10 ms. Sender and receiver share the WSL kernel's CLOCK_MONOTONIC, so
one-way delay is exact. (Not CLOCK_REALTIME: WSL steps it by up to ~1 s every ~32 s.) Prints JSON: loss %, loss-burst durations, one-way delay percentiles, fraction of 100 ms
windows with a delay spike, RTT percentiles, and delivered Mbps per 10 s phase.
"""
import argparse
import json
import os
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = 39000  # inside bench-c (own port space); the sender binds an ephemeral port in root ns


def pct(v, p):
    v = sorted(v)
    if not v:
        return None
    k = (len(v) - 1) * p / 100
    lo = int(k)
    hi = min(lo + 1, len(v) - 1)
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def receiver(seconds, out):
    """Runs inside bench-c (re-executed via ip netns exec)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    s.bind(("10.99.1.2", PORT))
    s.settimeout(1.0)
    end = time.monotonic() + seconds
    rows = []
    while time.monotonic() < end:
        try:
            data = s.recv(65536)
        except socket.timeout:
            continue
        now = time.monotonic()
        seq, sent = struct.unpack("!Qd", data[:16])
        rows.append((seq, sent, now))
    with open(out, "w") as f:
        json.dump(rows, f)


def sender(seconds, mbps, size, t0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    pps = mbps * 1e6 / 8 / size
    pad = b"\0" * (size - 16)
    n = int(seconds * pps)
    for i in range(n):
        target = t0 + i / pps
        while True:
            d = target - time.monotonic()
            if d <= 0:
                break
            time.sleep(d if d > 0.002 else 0)
        s.sendto(struct.pack("!Qd", i, time.monotonic()) + pad, ("10.99.1.2", PORT))
    return n


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("profile", nargs="?")
    p.add_argument("--seconds", type=float, default=60)
    p.add_argument("--mbps", type=float, default=20)
    p.add_argument("--size", type=int, default=1250)
    p.add_argument("--out", default="/tmp/noah-bench-probe")
    p.add_argument("--recv", help=argparse.SUPPRESS)
    a = p.parse_args()
    if a.recv:
        return receiver(a.seconds, a.recv)
    prof = json.load(open(a.profile))
    os.makedirs(a.out, exist_ok=True)
    t0file = os.path.join(a.out, "t0")
    if os.path.exists(t0file):
        os.remove(t0file)
    recv_file = os.path.join(a.out, f"{prof['id']}-recv.json")
    imp = subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "impair.py"), "run", a.profile, "--t0-file", t0file,
                            "--duration", str(a.seconds + 3), "--log", os.path.join(a.out, f"{prof['id']}-impair.csv")])
    time.sleep(1.0)
    rcv = subprocess.Popen(["ip", "netns", "exec", "bench-c", sys.executable, "-I", os.path.abspath(__file__),
                            "--recv", recv_file, "--seconds", str(a.seconds + 2)])
    ping = subprocess.Popen(["ip", "netns", "exec", "bench-c", "ping", "-D", "-i", "0.01", "-w", str(int(a.seconds)),
                             "10.99.0.1"], stdout=subprocess.PIPE, text=True)
    time.sleep(0.5)
    t0 = time.monotonic() + 0.2
    with open(t0file + ".tmp", "w") as f:
        f.write(f"{int((time.time() + 0.2) * 1e6)} {int(t0 * 1e6)}")
    os.replace(t0file + ".tmp", t0file)
    sent = sender(a.seconds, a.mbps, a.size, t0)
    rcv.wait()
    ping_out = ping.communicate()[0]
    imp.wait()

    rows = json.load(open(recv_file))
    got = {seq: (snt, arr) for seq, snt, arr in rows}
    owd = [(arr - snt) * 1000 for snt, arr in got.values()]
    pps = a.mbps * 1e6 / 8 / a.size
    # loss bursts in time
    bursts, cur = [], 0
    for i in range(sent):
        if i not in got:
            cur += 1
        elif cur:
            bursts.append(cur / pps * 1000)
            cur = 0
    if cur:
        bursts.append(cur / pps * 1000)
    # spike windows: 100 ms windows whose max one-way delay exceeds base + 40 ms
    base = prof.get("rtt_ms", 0) / 2
    win = {}
    for seq, (snt, arr) in got.items():
        k = int((snt - t0) / 0.1)
        win[k] = max(win.get(k, 0), (arr - snt) * 1000)
    spiky = sum(1 for v in win.values() if v > base + 40)
    # delivered rate per 10 s phase (by arrival time)
    phases = {}
    for snt, arr in got.values():
        ph = int((arr - t0) // 10)
        phases[ph] = phases.get(ph, 0) + a.size * 8
    rtts = []
    for line in ping_out.splitlines():
        if "time=" in line:
            rtts.append(float(line.split("time=")[1].split()[0]))
    res = {
        "profile": prof["id"], "seconds": a.seconds, "offered_mbps": a.mbps, "packet_bytes": a.size,
        "sent": sent, "received": len(got), "loss_pct": round(100 * (1 - len(got) / sent), 3),
        "loss_bursts": len(bursts), "loss_burst_ms_median": round(statistics.median(bursts), 1) if bursts else None,
        "loss_burst_ms_p90": round(pct(bursts, 90), 1) if bursts else None,
        "owd_ms_p50": round(pct(owd, 50), 2), "owd_ms_p95": round(pct(owd, 95), 2), "owd_ms_p99": round(pct(owd, 99), 2),
        "owd_ms_max": round(max(owd), 2), "owd_ms_sd": round(statistics.pstdev(owd), 2),
        "spike_windows_pct": round(100 * spiky / max(1, len(win)), 1),
        "rtt_ms_p50": round(pct(rtts, 50), 2) if rtts else None, "rtt_ms_p95": round(pct(rtts, 95), 2) if rtts else None,
        "rtt_ms_sd": round(statistics.pstdev(rtts), 2) if len(rtts) > 1 else None,
        "delivered_mbps_per_10s": [round(phases.get(k, 0) / 10 / 1e6, 2) for k in range(int(a.seconds // 10))],
    }
    print(json.dumps(res))
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "impair.py"), "clear"])


if __name__ == "__main__":
    sys.exit(main() or 0)
