#!/usr/bin/env python3
"""End-to-end test of Sunshine-NOAH stream unlock against the service that is running now.

    test-stream.py [--prepare-trial BUILD] [--scenario cmd|desktop ...] [--seconds 20]

Holds the `service` lock for the whole run (COORDINATION.md). With --prepare-trial it first
switches to stock, re-prepares arm `trial` on BUILD with `abr_enabled` and `noah_unlock` enabled,
and switches to `arm-trial` (the boot target stays as it is). Unlike `noah/bench/run.py run`, it
never switches back to stock or removes arms at the end.

Each scenario:
  1. refuses if a stream is active or someone used the console in the last 30 minutes;
  2. locks the console session (LockWorkStation as the user) and checks WTS says locked
     (with --signed-out, the first scenario instead checks that nobody is signed in, e.g. after
     a reboot);
  3. streams with the bench client (`cmd`: the NOAH Bench app, mpv, a Sunshine app with a cmd;
     `desktop`: the Desktop app, no cmd), polling the session state while it runs;
  4. after the client quits, waits for the relock and checks WTS says locked again;
  5. prints the noah_unlock lines of Sunshine's log for the run.
The NOAH Bench app is added through the web API and apps.json is restored byte for byte.
"""
import argparse
import base64
import json
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
BENCH = HERE.parent / "bench"
sys.path.insert(0, str(BENCH))
sys.path.insert(0, str(BENCH / "lib"))
import remote  # noqa: E402
import run as bench  # noqa: E402

PC_UNLOCK = str(HERE / "pc-unlock.sh")
EXE = r"C:\Program Files\NOAH\stream-unlock\noah-unlock.exe"


def log(msg):
    print(time.strftime("%H:%M:%S ") + msg, flush=True)


def wts_state():
    """Console state as seen by an administrator (no user token check; that needs SYSTEM)."""
    out = subprocess.run(remote.WIN_SSH + [f'"{EXE}" state'], capture_output=True, text=True, timeout=60,
                         stdin=subprocess.DEVNULL).stdout.strip()
    m = re.search(r"wts=(\w+)", out)
    return m.group(1) if m else "?"


def system_state():
    return subprocess.run([PC_UNLOCK, "state"], capture_output=True, text=True, timeout=120).stdout.strip()


def owner_busy():
    st = bench.pc_status()
    if st.get("sunshine_streaming") == "True":
        return "a stream is active"
    if st.get("console_active") == "True" and st.get("console_user"):
        # A stream (and its unlock) counts as console input. Nobody can be using a locked desktop.
        if wts_state() != "locked":
            idle = st.get("console_input_idle_min")
            return f"the console is unlocked and was used {idle} min ago"
    return None


AGENT = "unlock"


def switch(target):
    """switch.ps1 under our lock (bench.switch_arm assumes the lock belongs to agent 'bench')."""
    out = remote.ps_file(bench.SWITCH, [target, "-Agent", AGENT, "-NoLock"], timeout=600)
    log(f"switch {target}: " + " ".join(out.split())[-300:])


def prepare_trial(build):
    switch("stock")
    ov = json.dumps({"abr_enabled": "enabled", "noah_unlock": "enabled"})
    out = remote.ps_file(bench.ARM_PS1, ["prepare", "-Name", "trial", "-Build", build, "-OverridesB64",
                                         base64.b64encode(ov.encode()).decode()], timeout=600)
    log(" ".join(out.split())[-300:])
    switch("arm-trial")
    log(f"running: {bench.arm_identity()}")


def scenario(name, seconds, results, signed_out=False):
    busy = owner_busy()
    if busy:
        raise SystemExit(f"not starting scenario {name}: {busy}")
    app = {"cmd": bench.APP_NAME, "desktop": "Desktop", "steam": "Steam Big Picture"}[name]
    log(f"--- scenario {name}: app {app!r}" + (" (from signed out)" if signed_out else ""))
    if signed_out:
        before = system_state()
        log(f"before stream (SYSTEM view): {before}")
        if "signed_in=no" not in before:
            raise SystemExit("--signed-out: someone is signed in on the console; stopping")
    else:
        subprocess.run([PC_UNLOCK, "lock"], check=True, timeout=120)
        for _ in range(10):
            if wts_state() == "locked":
                break
            time.sleep(1)
        before = system_state()
        log(f"before stream (SYSTEM view): {before}")
        if "wts=locked" not in before:
            raise SystemExit("the session did not lock; stopping")

    samples = []
    stop = threading.Event()

    def poll():
        t0 = time.time()
        while not stop.is_set():
            samples.append((round(time.time() - t0, 1), wts_state()))
            time.sleep(1)

    off = bench.sunshine_log_size()
    poller = threading.Thread(target=poll, daemon=True)
    poller.start()
    t_launch = time.time()
    out_dir = f"/tmp/noah-unlock-test-{name}-{int(t_launch)}"
    cl = subprocess.run(remote.WSL_SSH + [f"mkdir -p {out_dir} && " + bench.client_cmd(
        f"--app '{app}' --out {out_dir} --seconds {seconds} --bitrate 20000 --width 1920 --height 1080 "
        f"--fps 60 --iface bc0")], capture_output=True, text=True, timeout=seconds + 240, stdin=subprocess.DEVNULL)
    t_end = time.time()
    log(f"client rc={cl.returncode} after {t_end - t_launch:.1f} s: "
        + " | ".join(l for l in cl.stderr.strip().splitlines()[-4:]))
    # Relock happens when the last stream session ends; give it a few seconds.
    for _ in range(20):
        if wts_state() == "locked":
            break
        time.sleep(1)
    time.sleep(2)
    stop.set()
    poller.join(timeout=10)
    after = system_state()
    log(f"after stream (SYSTEM view): {after}")
    first_unlocked = next((t for t, s in samples if s == "unlocked"), None)
    log(f"WTS samples (s since launch request, state): {samples}")
    slog = bench.sunshine_log_since(off)
    lines = [l for l in slog.splitlines() if "noah_unlock" in l or "Executing" in l or "launch" in l.lower()]
    for l in lines[:40]:
        print("  log| " + l.strip()[:220])
    ok = (cl.returncode == 0 and first_unlocked is not None and "wts=locked" in after)
    results.append({"scenario": name, "app": app, "client_rc": cl.returncode, "first_unlocked_s": first_unlocked,
                    "locked_after": "wts=locked" in after, "ok": ok})
    log(f"scenario {name}: {'PASS' if ok else 'FAIL'}")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--prepare-trial", metavar="BUILD")
    p.add_argument("--scenario", action="append", choices=["cmd", "desktop", "steam"], default=[])
    p.add_argument("--seconds", type=int, default=20)
    p.add_argument("--signed-out", action="store_true",
                   help="first scenario starts with nobody signed in (after a reboot) instead of locking")
    a = p.parse_args()
    bench.ensure_hold(2)
    busy = owner_busy()
    if busy:
        raise SystemExit(f"not starting: {busy}")
    token = remote.lock_acquire("service", "stream-unlock end-to-end test", agent=AGENT)
    if not token:
        raise SystemExit("service lock is held: " + str(remote.lock_owner("service")))
    backup = None
    results = []
    try:
        hashes_before = bench.stock_hashes()
        if a.prepare_trial:
            prepare_trial(a.prepare_trial)
        if a.scenario:
            bench.net_up()
        if "cmd" in a.scenario:
            backup = bench.apps_install(time.strftime("%Y%m%d-%H%M%S"))
        for i, s in enumerate(a.scenario):
            remote.lock_heartbeat("service", token)
            scenario(s, a.seconds, results, signed_out=a.signed_out and i == 0)
            time.sleep(5)
    finally:
        try:
            remote.wsl(bench.client_cmd("--quit"), check=False, timeout=60)
            if backup:
                bench.apps_restore(backup)
            hashes_after = bench.stock_hashes()
            log(f"stock config identical: {hashes_after == hashes_before} "
                f"(sunshine.conf {hashes_after['sunshine.conf'][:16]}, apps.json {hashes_after['apps.json'][:16]})")
        finally:
            log("service lock: " + remote.lock_release("service", token))
    print(json.dumps(results, indent=1))
    sys.exit(0 if results and all(r["ok"] for r in results) else (0 if not a.scenario else 1))


if __name__ == "__main__":
    main()
