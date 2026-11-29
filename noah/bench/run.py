#!/usr/bin/env python3
"""Sunshine-NOAH bench runner. Runs on NOAH and drives the gaming PC (Windows + WSL).

    run.py sync                      copy noah/bench to WSL, build the client, upload PC scripts
    run.py check                     PC power, console user, locks, quiet sample, pairing
    run.py pair                      pair the bench client (PIN entered through Sunshine's web API)
    run.py run --arms base,abr --profiles P0,...,P5 --reps 3 [--functional]
                                     arms are noah/bench/arms/<name>.json, 'stock', or a raw build id
    run.py netcal [--profiles ...]   network-level calibration of the profiles (no Sunshine)
    run.py analyze SESSION_DIR       recompute summaries and the report
    run.py cleanup                   emergency restore (app entry, apps.json, qdiscs, lock)

See noah/bench/README.md. Credentials stay in ~/.config/dafleet/sunshine-gamingpc.json on NOAH
and are never printed.
"""
import argparse
import base64
import json
import os
import re
import shutil
import signal
import ssl
import subprocess
import sys
import time
import urllib.request
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "lib"))
import analyze  # noqa: E402
import remote  # noqa: E402

REPO = HERE.parent.parent
CREDS = Path.home() / ".config/dafleet/sunshine-gamingpc.json"
LOCAL_RESULTS = Path.home() / ".local/share/noah-bench/results"
WSL_HOME = "/home/peyton"
# NOAH_BENCH_WSL_DIR: a separate WSL copy, so a modified client does not replace the shared one.
WSL_BENCH = os.environ.get("NOAH_BENCH_WSL_DIR", f"{WSL_HOME}/sunshine-noah-bench")
WSL_RESULTS = f"{WSL_HOME}/bench-results"
WSL_KEYS = f"{WSL_HOME}/.local/share/noah-bench/keys"
CLIENT = f"{WSL_BENCH}/client/build/noah-bench-client"
CLIENT_FIX = f"{WSL_BENCH}/client/build-fix/noah-bench-client"  # moonlight-common-c "fix" variant
WIN = remote.WIN_BENCH
SAMPLER = WIN + r"\host\sampler.ps1"
SWITCH = r"D:\sunshine-noah\bin\switch.ps1"
ARM_PS1 = WIN + r"\host\arm.ps1"
ARMS_DIR = HERE / "arms"
WIN_RESULTS = r"D:\sunshine-noah\bench-results"
STOCK_CONF = r"C:\Program Files\Sunshine\config\sunshine.conf"
APPS_JSON = r"C:\Program Files\Sunshine\config\apps.json"
SUNSHINE_LOG = r"C:\Program Files\Sunshine\config\sunshine.log"
CLIP = WIN + r"\workload\noah-bench-workload.mkv"
CLIP_SHA256 = "45a034d2a980aa73dbccff29185935b13594750e770dfa42ff0e36e405d6a154"
MPV = WIN + r"\tools\mpv\mpv.exe"
APP_NAME = "NOAH Bench"
WARMUP_S = 10
QUIET_LIMIT = 5.0


def log(msg):
    print(time.strftime("%H:%M:%S ") + msg, flush=True)


# ----------------------------------------------------------------------------- Sunshine API

def api(method, path, body=None, timeout=15):
    c = json.loads(CREDS.read_text())
    auth = base64.b64encode(f"{c['username']}:{c['password']}".encode()).decode()
    req = urllib.request.Request(c["url"].rstrip("/") + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": "Basic " + auth, "Content-Type": "application/json"})
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE  # Sunshine's self-signed LAN certificate
    with urllib.request.urlopen(req, context=ctx, timeout=timeout) as r:
        return json.loads(r.read() or b"{}")


# ----------------------------------------------------------------------------- WSL helpers

def client_cmd(args, variant="stock"):
    exe = CLIENT_FIX if variant == "fix" else CLIENT
    return f"sudo ip netns exec bench-c runuser -u peyton -- {exe} --keydir {WSL_KEYS} {args}"


def net_up():
    remote.wsl(f"sudo {WSL_BENCH}/netns/bench-net.sh up >/dev/null")


def cmd_sync(a):
    subprocess.run(["rsync", "-a", "--delete", "--exclude", "client/third_party", "--exclude", "client/build", "--exclude", "client/build-fix",
                    "--exclude", "results", "--exclude", "__pycache__", f"{HERE}/", f"gamingpc-wsl:{WSL_BENCH}/"],
                   check=True)
    log("synced to WSL; building client")
    print(remote.wsl(f"cd {WSL_BENCH}/client && ./deps.sh && cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo"
                     f" >/dev/null && cmake --build build -j8 2>&1 | tail -1"
                     f" && cmake -S . -B build-fix -DCMAKE_BUILD_TYPE=RelWithDebInfo -DNOAH_MLC_VARIANT=fix"
                     f" >/dev/null && cmake --build build-fix -j8 2>&1 | tail -1", timeout=900))
    for f in ("sampler.ps1", "lock-keeper.ps1", "arm.ps1"):
        remote.upload(HERE / "host" / f, WIN + "\\host\\" + f)
    log("uploaded host scripts")


# ----------------------------------------------------------------------------- checks

def pc_status():
    out = subprocess.run(["gamingpc", "status"], capture_output=True, text=True, timeout=60).stdout
    st = {}
    for line in out.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            st[k.strip()] = v.strip()
    return st


def quiet_sample(seconds=10):
    out = remote.ps_file(SAMPLER, ["-Seconds", str(seconds), "-Mode", "quiet"], timeout=seconds + 60)
    line = [l for l in out.splitlines() if l.startswith("quiet,")][-1]
    _, avg, mx, ws, top = (line.split(",", 4) + [""])[:5]
    return {"avg": float(avg), "max": float(mx), "sunshine_ws": float(ws), "top": top}


def ensure_hold(hours):
    """Keep the PC powered for `hours`. Only ever extends Metal Bunny's hold: `mb hold`
    replaces the hold, and Metal Bunny's idle power-off does not see bench activity."""
    try:
        until = json.loads((Path.home() / ".local/state/metal-bunny/gamingpc-hold").read_text()).get("until", 0)
    except (OSError, ValueError):
        until = 0
    if until - time.time() < hours * 3600:
        subprocess.run(["mb", "hold", f"{int(hours + 1)}h"], check=False)


def owner_stream_active():
    """Between runs our client has quit, so a bound UDP 47998 means someone else streams. Two checks 10 s
    apart, so the tail of our own session teardown is not mistaken for one."""
    if pc_status().get("sunshine_streaming") != "True":
        return False
    time.sleep(10)
    return pc_status().get("sunshine_streaming") == "True"


def cmd_check(a):
    st = pc_status()
    log(f"PC: windows_ssh={st.get('windows_ssh')} console_user={st.get('console_user')!r} "
        f"streaming={st.get('sunshine_streaming')} busy={st.get('busy')}")
    for name in ("service", "cpu-heavy"):
        o = remote.lock_owner(name)
        log(f"lock {name}: " + ("free" if o is None else o.replace("\n", " | ")))
    q = quiet_sample(10)
    log(f"background CPU {q['avg']:.2f}% (max {q['max']:.2f}), idle Sunshine WS {q['sunshine_ws'] / 2**20:.1f} MB;"
        f" top: {q['top']}")
    net_up()
    log("bench client app list (paired?):")
    print(remote.wsl(client_cmd("--list"), check=False, timeout=60))


def cmd_pair(a):
    token = remote.lock_acquire("service", "bench: pair the bench client")
    if not token:
        sys.exit("service lock is held: " + str(remote.lock_owner("service")))
    try:
        net_up()
        p = remote.wsl_popen(client_cmd("--pair"), stdout=subprocess.PIPE)
        pin = None
        for line in p.stdout:
            line = line.strip()
            if line == "ALREADY_PAIRED":
                log("already paired")
                break
            if line.startswith("PIN "):
                pin = line[4:]
                break
        if pin:
            pid = None
            for _ in range(40):
                pend = api("GET", "/api/pin").get("pairings", [])
                cand = [x for x in pend if x.get("name") == "roth"]
                if cand:
                    pid = cand[-1]["id"]
                    break
                time.sleep(0.5)
            if not pid:
                p.kill()
                sys.exit("no pending pairing request appeared in Sunshine")
            res = api("POST", "/api/pin", {"pairing_id": pid, "pin": pin, "name": "noah-bench"})
            log(f"PIN submitted: status={res.get('status')}")
        rest = p.communicate(timeout=60)
        log("client: " + " ".join(rest[0].split()))
    finally:
        log("service lock: " + remote.lock_release("service", token))


# ----------------------------------------------------------------------------- apps.json

def mpv_cmd():
    args = ["--fs", "--fs-screen=0", "--screen=0", "--ontop", "--no-border", "--no-osc", "--osd-level=0",
            "--no-input-default-bindings", "--input-vo-keyboard=no", "--cursor-autohide=always", "--loop-file=inf",
            "--no-audio", "--hwdec=auto-safe", "--force-window=immediate", "--title=noah-bench",
            rf"--log-file={WIN}\logs\mpv.log"]
    return f'"{MPV}" ' + " ".join(args) + f' "{CLIP}"'


def apps_install(stamp):
    backup = WIN + rf"\backup\apps.json.{stamp}"
    remote.ps(f"New-Item -ItemType Directory -Force '{WIN}\\backup','{WIN}\\logs' | Out-Null; "
              f"Copy-Item -LiteralPath '{APPS_JSON}' -Destination '{backup}'; "
              f"$h=(Get-FileHash -Algorithm SHA256 '{CLIP}').Hash.ToLower(); "
              f"if ($h -ne '{CLIP_SHA256}') {{ throw 'workload clip hash mismatch' }}", timeout=120)
    apps = api("GET", "/api/apps").get("apps", [])
    if any(x.get("name") == APP_NAME for x in apps):
        log(f"'{APP_NAME}' already present")
        return backup
    body = {"index": -1, "name": APP_NAME, "cmd": mpv_cmd(), "output": "", "working-dir": WIN + r"\workload",
            "prep-cmd": [], "detached": [], "exclude-global-prep-cmd": False, "elevated": False,
            "auto-detach": True, "wait-all": True, "exit-timeout": 5, "image-path": ""}
    api("POST", "/api/apps", body)
    log(f"added '{APP_NAME}' to apps.json (backup {backup})")
    return backup


def apps_restore(backup):
    apps = api("GET", "/api/apps").get("apps", [])
    for i, x in enumerate(apps):
        if x.get("name") == APP_NAME:
            api("DELETE", f"/api/apps/{i}")
            break
    # The API rewrites the file (sorted, reformatted); put the original bytes back.
    remote.ps(f"Copy-Item -LiteralPath '{backup}' -Destination '{APPS_JSON}' -Force; "
              f"if ((Get-FileHash '{backup}').Hash -ne (Get-FileHash '{APPS_JSON}').Hash) {{ throw 'restore failed' }}")
    names = [x.get("name") for x in api("GET", "/api/apps").get("apps", [])]
    log(f"apps.json restored from {backup}; apps now: {names}")


# ----------------------------------------------------------------------------- arms

def load_arm(name):
    """An arm: noah/bench/arms/<name>.json ({build, overrides}), 'stock', or a raw build id (run with
    the shared stock config, as before arms existed)."""
    f = ARMS_DIR / f"{name}.json"
    if f.exists():
        d = json.loads(f.read_text())
        d["name"] = name
        d.setdefault("overrides", {})
        return d
    if name == "stock":
        return {"name": "stock", "build": "stock", "overrides": {}}
    return {"name": name, "build": name, "overrides": None, "raw": True}


def arm_target(arm):
    """switch.ps1 target: stock, arm-<name> (prepared instance), or a raw build id."""
    if arm["build"] == "stock":
        return "stock"
    return arm["build"] if arm.get("raw") else f"arm-{arm['name']}"


def arm_overrides(arm, session):
    return {k: str(v).replace("{session}", session).replace("{arm}", arm["name"])
            for k, v in (arm.get("overrides") or {}).items()}


def prepare_arm(arm, session):
    ov = json.dumps(arm_overrides(arm, session))
    out = remote.ps_file(ARM_PS1, ["prepare", "-Name", arm["name"], "-Build", arm["build"],
                                   "-OverridesB64", base64.b64encode(ov.encode()).decode()], timeout=600)
    log(" ".join(out.split())[-300:])


def stock_hashes():
    """SHA-256 of the stock sunshine.conf and apps.json (must be identical after a session)."""
    out = remote.ps(f"foreach ($f in '{STOCK_CONF}','{APPS_JSON}') {{ (Get-FileHash -Algorithm SHA256 -LiteralPath $f)"
                    f".Hash.ToLower() }}")
    conf, apps = out.split()[:2]
    return {"sunshine.conf": conf, "apps.json": apps}


def fetch_abr_metrics(arm, session, run_name, sunshine_log, local):
    r"""Move this run's ABR metrics CSV (one file per stream session in the arm's abr_metrics_path)
    to D:\sunshine-noah\bench-results\<session>\<run>\abr-metrics.csv and copy it next to the
    run's other data. Returns the original file name, or None."""
    if not arm_overrides(arm, session).get("abr_metrics_path"):
        return None
    files = re.findall(r"ABR: writing per-tick metrics to (.+?\.csv)", sunshine_log)
    if not files:
        log("  no 'ABR: writing per-tick metrics' line in the run's log")
        return None
    src = files[-1].strip()
    dst_dir = WIN_RESULTS + "\\" + session + "\\" + run_name
    dst = dst_dir + r"\abr-metrics.csv"
    # The file stays open until Sunshine tears the session down; retry the move for up to 60 s.
    out = remote.ps(f"""
New-Item -ItemType Directory -Force '{dst_dir}' | Out-Null
$ok = $false
for ($i = 0; $i -lt 60 -and -not $ok; $i++) {{
  try {{ Move-Item -LiteralPath '{src}' -Destination '{dst}' -Force -ErrorAction Stop; $ok = $true }}
  catch {{ Start-Sleep -Seconds 1 }}
}}
if (-not $ok) {{ Copy-Item -LiteralPath '{src}' -Destination '{dst}' -Force; 'COPIED' }} else {{ 'MOVED' }}
""", timeout=120)
    subprocess.run(["scp", "-q", "-F", remote.FLEET_SSH_CONFIG, "-o", "BatchMode=yes",
                    "fleet-gamingpc-windows:" + dst.replace("\\", "/"), str(local / "abr-metrics.csv")],
                   check=False, timeout=120, stdin=subprocess.DEVNULL)
    log(f"  ABR metrics {out.strip()} -> {dst}")
    return src.rsplit("\\", 1)[-1]


def arm_identity():
    out = remote.ps(r"""
$p = Get-CimInstance Win32_Process -Filter "Name='sunshine.exe'" | Select -First 1
if (-not $p) { 'none'; exit 0 }
$v = (Get-Item $p.ExecutablePath).VersionInfo.FileVersion
$h = (Get-FileHash -Algorithm SHA256 $p.ExecutablePath).Hash.ToLower().Substring(0,12)
"$($p.ExecutablePath)|$v|$h"
""").strip()
    return out


def switch_arm(arm):
    target = arm_target(arm) if isinstance(arm, dict) else arm
    if target == "stock" and not remote.ps(f"Test-Path '{SWITCH}'").strip() == "True":
        log("no switch.ps1 installed; stock is the running service")
        return
    out = remote.ps_file(SWITCH, [target, "-Agent", "bench", "-NoLock"], timeout=600)
    log(f"switch {target}: " + " ".join(out.split())[-300:])


# ----------------------------------------------------------------------------- one run

def win_utc_offset_min():
    return int(remote.ps("[int][TimeZoneInfo]::Local.GetUtcOffset((Get-Date)).TotalMinutes").strip())


def sunshine_log_size():
    return int(remote.ps(f"(Get-Item -LiteralPath '{SUNSHINE_LOG}').Length").strip())


def sunshine_log_since(offset):
    script = (f"$fs=[IO.File]::Open('{SUNSHINE_LOG}','Open','Read','ReadWrite'); "
              f"$o={offset}; if ($fs.Length -lt $o) {{ $o=0 }}; $null=$fs.Seek($o,'Begin'); "
              f"$sr=New-Object IO.StreamReader($fs); $sr.ReadToEnd(); $sr.Close()")
    return remote.ps(script, timeout=60, check=False)


def run_seconds(a, profile):
    """Run length for a profile. --quick shortens runs, but a one-off capacity schedule (P4: drop at 30 s,
    back at 50 s) needs the event plus 10 s of recovery, so it gets at least last step + 10 s."""
    secs = a.seconds
    sched = profile.get("capacity_schedule")
    if a.quick and sched and not sched.get("repeat_s"):
        secs = max(secs, int(sched["steps"][-1][0]) + 10)
    return secs


def run_one(sess, armd, prof_id, bitrate, rep, a, run_idx):
    arm = armd["name"]
    profile = json.loads((HERE / "profiles" / f"{prof_id}.json").read_text())
    secs = run_seconds(a, profile)
    name = f"{run_idx:03d}-{prof_id}-{bitrate // 1000}M-{arm}-r{rep}"
    local = sess["local"] / name
    local.mkdir(parents=True)
    wsl_dir = f"{sess['wsl']}/{name}"
    remote.wsl(f"mkdir -p {wsl_dir}")
    meta = {"run": name, "arm": arm, "profile": prof_id, "bitrate_kbps": bitrate, "rep": rep,
            "seconds": secs, "warmup_s": a.warmup, "quiet_limit_pct": QUIET_LIMIT, "quick": a.quick,
            "win_utc_offset_min": sess["tz"], "arm_identity": sess["arm_identity"].get(arm),
            "arm_build": armd["build"], "arm_overrides": arm_overrides(armd, sess["name"]),
            "functional": a.functional, "client_args": a.client_args, "client_variant": a.client_variant}
    # quiet host
    if not a.functional:
        wait_cpu_heavy_free()
    q = quiet_sample(a.quiet_s)
    for attempt in range(6):
        if a.functional or q["avg"] <= QUIET_LIMIT:
            break
        log(f"background CPU {q['avg']:.1f}% > {QUIET_LIMIT}% ({q['top']}); waiting 30 s")
        time.sleep(30)
        q = quiet_sample(a.quiet_s)
    meta["quiet"] = q
    log(f"run {name}: background CPU {q['avg']:.2f}%")
    off = sunshine_log_size()
    host_f = open(local / "host.csv", "w")
    tail_s = 12 if a.quick else 40  # sampler runs past the stream end (launch + quit); --quick trims the idle tail
    sampler = remote.ps_popen(f"& '{SAMPLER}' -Seconds {secs + tail_s}", stdout=host_f)
    # The impairment controller waits for the client's stream_start file.
    imp = remote.wsl_popen(f"sudo python3 -I {WSL_BENCH}/netns/impair.py run {WSL_BENCH}/profiles/{prof_id}.json "
                           f"--t0-file {wsl_dir}/stream_start --duration {secs + 5} --log {wsl_dir}/impair.csv "
                           f"--wait 90", stdout=subprocess.PIPE)
    time.sleep(2)
    t_start = time.time()
    cl = subprocess.run(remote.WSL_SSH + [client_cmd(
        f"--app '{APP_NAME if not a.app else a.app}' --out {wsl_dir} --seconds {secs} --bitrate {bitrate} "
        f"--width 1920 --height 1080 --fps 60 --iface bc0 {a.client_args}", a.client_variant)],
        capture_output=True, text=True,
        timeout=secs + 180, stdin=subprocess.DEVNULL)
    (local / "client.stderr").write_text(cl.stderr)
    log(f"client rc={cl.returncode}: {cl.stderr.strip().splitlines()[-1] if cl.stderr.strip() else ''}")
    try:
        imp_out = imp.communicate(timeout=secs + 120)
        (local / "impair.stderr").write_text(imp_out[1] or "")
    except subprocess.TimeoutExpired:
        imp.kill()
        remote.wsl("sudo pkill -f '[i]mpair.py run'; sudo python3 -I " + WSL_BENCH + "/netns/impair.py clear",
                   check=False)
    # stop the sampler once the run is over
    try:
        sampler.wait(timeout=max(5, secs + tail_s + 5 - (time.time() - t_start)))
    except subprocess.TimeoutExpired:
        sampler.kill()
    host_f.close()
    slog = sunshine_log_since(off)
    (local / "sunshine.log").write_text(slog)
    meta["abr_metrics_file"] = fetch_abr_metrics(armd, sess["name"], name, slog, local)
    subprocess.run(["rsync", "-rt", f"gamingpc-wsl:{wsl_dir}/", f"{local}/"], check=False)
    (local / "meta.json").write_text(json.dumps(meta, indent=1))
    summary = analyze.run_summary(local, profile, meta) if (local / "client.json").exists() else {
        "run": name, "arm": arm, "profile": prof_id, "bitrate_kbps": bitrate, "rep": rep, "valid": False,
        "notes": [f"client failed rc={cl.returncode}"]}
    (local / "summary.json").write_text(json.dumps(summary, indent=1))
    subprocess.run(["rsync", "-rt", f"{local}/", f"gamingpc-wsl:{wsl_dir}/"], check=False)
    keys = ("delivered_fps", "unrecoverable_loss_pct", "stall_ms_per_min", "video_mbps", "excess_rtt_p95_ms",
            "sunshine_cpu_avg_pct", "abr_bitrate_changes", "abr_fec_mean_pct", "abr_bitrate_min_kbps")
    log(f"  {name}: valid={summary.get('valid')} " + " ".join(f"{k}={summary.get(k)}" for k in keys)
        + (f" notes={summary['notes']}" if summary.get("notes") else ""))
    return summary


def wait_cpu_heavy_free(max_wait_s=6 * 3600):
    t0 = time.time()
    announced = False
    while True:
        o = remote.lock_owner("cpu-heavy")
        if o is None:
            return
        if not announced:
            log("cpu-heavy lock held (" + o.replace("\n", " | ") + "); measured runs wait")
            announced = True
        if time.time() - t0 > max_wait_s:
            raise SystemExit("cpu-heavy lock still held after waiting")
        time.sleep(60)


# ----------------------------------------------------------------------------- session

def cmd_run(a):
    arms = a.arms.split(",")
    armd = {n: load_arm(n) for n in arms}
    profiles = a.profiles.split(",")
    configs = []
    for p in profiles:
        rates = [20000] + ([40000] if p in ("P0", "P1") and not a.no_40 else [])
        if a.bitrate:
            rates = [a.bitrate]
        configs += [(p, br) for br in rates]
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    session = f"{stamp}-{'functional' if a.functional else 'measured'}"
    sess = {"local": LOCAL_RESULTS / session, "wsl": f"{WSL_RESULTS}/{session}", "arm_identity": {},
            "name": session}
    sess["local"].mkdir(parents=True)
    n_runs = len(configs) * a.reps * len(arms)
    log(f"session {session}: {n_runs} runs ({len(configs)} configs x {a.reps} reps x {len(arms)} arms)")
    ensure_hold(n_runs * (a.seconds + 60) / 3600 + 1.5)
    st = pc_status()
    if st.get("sunshine_streaming") == "True":
        sys.exit("a Sunshine stream is active (the owner may be using the PC); not starting")
    if st.get("console_user") in ("", None) and not a.app:
        log("WARNING: no user is logged in at the PC console; Sunshine cannot launch the workload app "
            "(src/platform/windows/misc.cpp refuses to launch without a user token)")
    if not a.functional:
        wait_cpu_heavy_free()
    token = remote.lock_acquire("service", f"bench session {session}")
    if not token:
        sys.exit("service lock is held: " + str(remote.lock_owner("service")))
    backup = None
    summaries = []
    current_arm = None
    hashes_before = hashes_after = None
    prepared = False
    try:
        sess["tz"] = win_utc_offset_min()
        hashes_before = stock_hashes()
        log(f"stock sunshine.conf {hashes_before['sunshine.conf'][:16]}…, apps.json {hashes_before['apps.json'][:16]}…")
        for n in arms:
            if armd[n]["build"] != "stock" and not armd[n].get("raw"):
                prepare_arm(armd[n], session)
                prepared = True
        net_up()
        if not a.app:
            backup = apps_install(stamp)
        run_idx = 0
        for prof, br in configs:
            for rep in range(1, a.reps + 1):
                # --quick: ABBA order (reversed on even reps): still interleaved, one switch fewer per pair.
                for arm in (arms[::-1] if a.quick and rep % 2 == 0 else arms):
                    run_idx += 1
                    remote.lock_heartbeat("service", token)
                    ensure_hold(2)
                    if run_idx > 1 and owner_stream_active():
                        raise SystemExit("a Sunshine stream is active between bench runs (the owner?); stopping")
                    if arm != current_arm:
                        switch_arm(armd[arm])
                        current_arm = arm
                        sess["arm_identity"].setdefault(arm, arm_identity())
                    for attempt in range(1 + a.retries):
                        s = run_one(sess, armd[arm], prof, br, rep, a, run_idx)
                        if s.get("valid") or a.functional:
                            break
                        log(f"run invalid ({s.get('notes')}); retry {attempt + 1}/{a.retries}")
                        run_idx += 1
                    summaries.append(s)
                    time.sleep(3)
    finally:
        try:
            remote.wsl(f"sudo python3 -I {WSL_BENCH}/netns/impair.py clear", check=False)
            remote.wsl(client_cmd("--quit"), check=False, timeout=60)
            if backup:
                apps_restore(backup)
            if current_arm not in (None, "stock"):
                switch_arm("stock")
            log(f"stock identity: {arm_identity()}")
            if prepared:
                log(" ".join(remote.ps_file(ARM_PS1, ["remove-all"], timeout=300).split()))
            hashes_after = stock_hashes()
            same = hashes_after == hashes_before
            log(f"stock config after session: sunshine.conf {hashes_after['sunshine.conf'][:16]}…, apps.json "
                f"{hashes_after['apps.json'][:16]}… -> {'IDENTICAL' if same else 'CHANGED (restore from backup!)'}")
        finally:
            log("service lock: " + remote.lock_release("service", token))
    meta = {"session": session, "date": datetime.now().isoformat(timespec="seconds"), "arms": arms,
            "arm_identity": sess["arm_identity"], "profiles": profiles, "reps": a.reps, "seconds": a.seconds,
            "warmup_s": a.warmup, "quick": a.quick, "client_args": a.client_args,
            "stream": "1920x1080 60 fps HEVC" + (f", client {a.client_args}" if a.client_args else ", packet size 1392 requested"),
            "workload": f"noah-bench-workload.mkv sha256 {CLIP_SHA256[:16]}…" if not a.app else f"app {a.app}",
            "functional": a.functional,
            "arm_defs": {n: {"build": armd[n]["build"], "overrides": arm_overrides(armd[n], session)} for n in arms},
            "stock_hashes_before": hashes_before, "stock_hashes_after": hashes_after,
            "stock_config_identical": hashes_before is not None and hashes_before == hashes_after}
    (sess["local"] / "session.json").write_text(json.dumps(meta, indent=1))
    print(analyze.report(sess["local"], summaries, meta, arms, a.p1_ref_mbps))
    subprocess.run(["rsync", "-rt", f"{sess['local']}/", f"gamingpc-wsl:{sess['wsl']}/"], check=False)
    log(f"raw data: NOAH {sess['local']}, WSL {sess['wsl']}")


def cmd_analyze(a):
    d = Path(a.session)
    meta = json.loads((d / "session.json").read_text())
    summaries = []
    for run in sorted(p for p in d.iterdir() if p.is_dir()):
        m = json.loads((run / "meta.json").read_text())
        prof = json.loads((HERE / "profiles" / f"{m['profile']}.json").read_text())
        s = analyze.run_summary(run, prof, m) if (run / "client.json").exists() else json.loads(
            (run / "summary.json").read_text())
        (run / "summary.json").write_text(json.dumps(s, indent=1))
        summaries.append(s)
    print(analyze.report(d, summaries, meta, meta["arms"], a.p1_ref_mbps))


def cmd_netcal(a):
    """Network-level calibration of every profile (no Sunshine): probe.py in WSL."""
    ensure_hold(1)
    if not a.functional:
        wait_cpu_heavy_free()
    net_up()
    rows = []
    for prof in a.profiles.split(","):
        secs = 70 if prof == "P4" else a.seconds
        out = remote.wsl(f"cd {WSL_BENCH} && sudo python3 -I netns/probe.py profiles/{prof}.json --seconds {secs} "
                         f"--mbps {a.mbps} 2>/tmp/noah-bench-probe.err; tail -1 /tmp/noah-bench-probe.err",
                         timeout=secs + 120)
        lines = out.strip().splitlines()
        res = json.loads(lines[0])
        res["scheduler"] = lines[-1].split(" ", 1)[1] if len(lines) > 1 else ""
        rows.append(res)
        log(json.dumps(res))
    hdr = ("| Profile | Loss % | Loss bursts (median / p90 ms) | One-way delay p50 / p95 / p99 ms (sd) | "
           "100 ms windows with a spike | RTT p50 / p95 ms (sd) | Delivered Mbps per 10 s |")
    lines = [hdr, "|---|---|---|---|---|---|---|"]
    for x in rows:
        lines.append(f"| {x['profile']} | {x['loss_pct']} | {x['loss_bursts']} "
                     f"({x['loss_burst_ms_median']} / {x['loss_burst_ms_p90']}) | {x['owd_ms_p50']} / {x['owd_ms_p95']} / "
                     f"{x['owd_ms_p99']} ({x['owd_ms_sd']}) | {x['spike_windows_pct']}% | {x['rtt_ms_p50']} / "
                     f"{x['rtt_ms_p95']} ({x['rtt_ms_sd']}) | {', '.join(str(v) for v in x['delivered_mbps_per_10s'])} |")
    text = "\n".join(lines) + "\n"
    print(text)
    d = LOCAL_RESULTS / f"netcal-{datetime.now().strftime('%Y%m%d-%H%M%S')}"
    d.mkdir(parents=True)
    (d / "netcal.json").write_text(json.dumps(rows, indent=1))
    (d / "netcal.md").write_text(text)
    log(f"saved {d}")


def cmd_cleanup(a):
    remote.wsl(f"sudo python3 -I {WSL_BENCH}/netns/impair.py clear", check=False)
    remote.wsl("sudo pkill -f '[n]oah-bench-client'", check=False)
    if a.backup:
        apps_restore(a.backup)
    if a.down:
        remote.wsl(f"sudo {WSL_BENCH}/netns/bench-net.sh down", check=False)
    if a.arms:
        # Only with the service lock free or ours: arm.ps1 refuses to delete a running arm.
        switch_arm("stock")
        log(" ".join(remote.ps_file(ARM_PS1, ["remove-all"], timeout=300).split()))
    log("service lock: " + str(remote.lock_owner("service")))


def _on_sigterm(signum, frame):
    # A watchdog (ab-full.sh) stops a session with SIGTERM; raising here runs cmd_run's finally block
    # (impairment cleared, apps.json restored, stock switched back, service lock released).
    raise SystemExit(143)


def main():
    signal.signal(signal.SIGTERM, _on_sigterm)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    sub.add_parser("sync")
    sub.add_parser("check")
    sub.add_parser("pair")
    s = sub.add_parser("run")
    s.add_argument("--arms", default="stock")
    s.add_argument("--profiles", default="P0,P1,P2,P3,P4,P5")
    s.add_argument("--reps", type=int, default=3)
    s.add_argument("--seconds", type=int, default=90)
    s.add_argument("--bitrate", type=int, help="override: only this bitrate (kbps) for every profile")
    s.add_argument("--no-40", action="store_true", help="skip the extra 40 Mbps runs of P0 and P1")
    s.add_argument("--retries", type=int, default=1, help="extra attempts for an invalid run")
    s.add_argument("--functional", action="store_true", help="unmeasured: ignore cpu-heavy and quiet checks")
    s.add_argument("--app", help="stream this existing app instead of installing the workload app")
    s.add_argument("--client-args", default="", help="extra client options, e.g. '--packet-size 1248 --no-rfi'")
    s.add_argument("--client-variant", choices=("stock", "fix"), default="stock",
                   help="client build: stock moonlight-common-c, or the recovered-shard-length patch")
    s.add_argument("--p1-ref-mbps", type=float, help="P4 recovery reference (base P1 video Mbps) if not in the session")
    s.add_argument("--quick", action="store_true",
                   help="short indicative preset: 30 s runs (P4 60 s), 5 s discarded, 2 reps, 20 Mbps only, ABBA "
                        "interleaving, 5 s quiet-host sample (the 5%% limit still applies), shorter host-sampler "
                        "tail; explicit --seconds/--reps win")
    s.add_argument("--warmup", type=int, help="seconds discarded at the start of each run (default 10, --quick 5)")
    s.add_argument("--quiet-s", type=int, help="pre-run quiet-host sample length (default 10, --quick 5)")
    s = sub.add_parser("netcal")
    s.add_argument("--profiles", default="P0,P1,P2,P3,P4,P5")
    s.add_argument("--seconds", type=int, default=60)
    s.add_argument("--mbps", type=float, default=20)
    s.add_argument("--functional", action="store_true")
    s = sub.add_parser("analyze")
    s.add_argument("session")
    s.add_argument("--p1-ref-mbps", type=float, help="P4 recovery reference (base P1 video Mbps) if not in the session")
    s = sub.add_parser("cleanup")
    s.add_argument("--backup", help=r"apps.json backup to restore (D:\sunshine-noah\bench\backup\...)")
    s.add_argument("--down", action="store_true", help="also remove the bench namespaces and relays")
    s.add_argument("--arms", action="store_true", help="also switch to stock and remove the arm instances")
    a = p.parse_args()
    if a.cmd == "run":
        explicit = set(x.split("=")[0] for x in sys.argv if x.startswith("--"))
        if a.quick:
            if "--seconds" not in explicit:
                a.seconds = 30
            if "--reps" not in explicit:
                a.reps = 2
            a.no_40 = True
        a.warmup = a.warmup if a.warmup is not None else (5 if a.quick else WARMUP_S)
        a.quiet_s = a.quiet_s if a.quiet_s is not None else (5 if a.quick else 10)
    {"sync": cmd_sync, "check": cmd_check, "pair": cmd_pair, "run": cmd_run, "analyze": cmd_analyze, "netcal": cmd_netcal,
     "cleanup": cmd_cleanup}[a.cmd](a)


if __name__ == "__main__":
    main()
