"""Remote execution and shared-resource locks for the Sunshine-NOAH bench (runs on NOAH).

Windows commands go through the daFleet SSH config (`fleet-gamingpc-windows`, default shell
cmd) as `powershell -EncodedCommand`, so scripts need no quoting. WSL commands go through
`ssh gamingpc-wsl`. Locks follow noah/COORDINATION.md: a lock is the directory
D:\\sunshine-noah\\locks\\<name>, created atomically, with owner.txt inside.
"""
import base64
import os
import socket
import subprocess
import time
from pathlib import Path

FLEET_SSH_CONFIG = str(Path.home() / ".config/dafleet/ssh_config")
WIN_SSH = ["ssh", "-F", FLEET_SSH_CONFIG, "-o", "BatchMode=yes", "-o", "ServerAliveInterval=15", "fleet-gamingpc-windows"]
WSL_SSH = ["ssh", "-o", "BatchMode=yes", "-o", "ServerAliveInterval=15", "gamingpc-wsl"]
LOCK_ROOT = r"D:\sunshine-noah\locks"
WIN_BENCH = r"D:\sunshine-noah\bench"


class RemoteError(RuntimeError):
    pass


def _encode(script):
    return base64.b64encode(("$ProgressPreference='SilentlyContinue'\n" + script).encode("utf-16-le")).decode()


def ps_args(script):
    return WIN_SSH + ["powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                      "-EncodedCommand", _encode(script)]


def ps(script, timeout=120, check=True):
    """Run a PowerShell script on Windows; return stdout (stderr CLIXML noise is dropped)."""
    p = subprocess.run(ps_args(script), capture_output=True, text=True, timeout=timeout, stdin=subprocess.DEVNULL)
    if check and p.returncode != 0:
        raise RemoteError(f"powershell rc={p.returncode}: {_clean(p.stderr)[-2000:]}")
    return p.stdout.replace("\r\n", "\n")


def upload(local_path, win_path):
    """Copy a local file to Windows (win_path like D:\\sunshine-noah\\bench\\x.ps1)."""
    win_dir = win_path.rsplit("\\", 1)[0]
    ps(f"New-Item -ItemType Directory -Force '{win_dir}' | Out-Null")
    dest = "fleet-gamingpc-windows:" + win_path.replace("\\", "/")
    subprocess.run(["scp", "-q", "-F", FLEET_SSH_CONFIG, "-o", "BatchMode=yes", str(local_path), dest],
                   check=True, timeout=300, stdin=subprocess.DEVNULL)


def ps_file_args(win_path, args=()):
    return WIN_SSH + ["powershell", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
                      "-File", win_path] + list(args)


def ps_file(win_path, args=(), timeout=600, check=True):
    """Run a .ps1 already on Windows (see upload())."""
    p = subprocess.run(ps_file_args(win_path, args), capture_output=True, text=True, timeout=timeout,
                       stdin=subprocess.DEVNULL)
    if check and p.returncode != 0:
        raise RemoteError(f"{win_path} rc={p.returncode}: {_clean(p.stderr)[-2000:]}")
    return p.stdout.replace("\r\n", "\n")


def _clean(stderr):
    return "\n".join(l for l in stderr.splitlines() if "CLIXML" not in l and not l.startswith("<Objs"))


def wsl(cmd, timeout=120, check=True, input=None):
    p = subprocess.run(WSL_SSH + [cmd], capture_output=True, text=True, timeout=timeout,
                       input=input, stdin=None if input is not None else subprocess.DEVNULL)
    if check and p.returncode != 0:
        raise RemoteError(f"wsl rc={p.returncode} for {cmd[:200]!r}: {p.stderr[-2000:]}")
    return p.stdout


def wsl_popen(cmd, stdout, stderr=subprocess.PIPE):
    return subprocess.Popen(WSL_SSH + [cmd], stdout=stdout, stderr=stderr, stdin=subprocess.DEVNULL, text=True)


def ps_popen(script, stdout, stderr=subprocess.PIPE):
    return subprocess.Popen(ps_args(script), stdout=stdout, stderr=stderr, stdin=subprocess.DEVNULL, text=True)


# --------------------------------------------------------------------------------------- locks

def lock_owner(name):
    out = ps(f"$p='{LOCK_ROOT}\\{name}'; if (Test-Path $p) {{ 'HELD'; "
             f"Get-Content -ErrorAction SilentlyContinue \"$p\\owner.txt\"; (Get-Item $p).CreationTime.ToString('o') }}"
             f" else {{ 'FREE' }}")
    lines = [l for l in out.splitlines() if l.strip()]
    if not lines or lines[0] == "FREE":
        return None
    return "\n".join(lines[1:]) or "(no owner.txt)"


def lock_acquire(name, purpose, agent="bench"):
    """Take a lock (BUILD's owner.txt format) and start a keeper process on the PC.

    Returns the token, or None if the lock is held. Call lock_heartbeat() at least every
    15 minutes while holding it, and lock_release() at the end.
    """
    token = f"bench-{socket.gethostname()}-{os.getpid()}-{int(time.time())}"
    keeper = WIN_BENCH + r"\host\lock-keeper.ps1"
    hb = WIN_BENCH + rf"\host\{name}.{token}.heartbeat"
    out = ps(f"""
$p='{LOCK_ROOT}\\{name}'
New-Item -ItemType Directory -Force '{LOCK_ROOT}' | Out-Null
try {{ New-Item -ItemType Directory -Path $p -ErrorAction Stop | Out-Null }} catch {{ 'HELD'; exit 0 }}
Set-Content -Path '{hb}' -Value 'hb'
Set-Content -Path "$p\\owner.txt" -Encoding ASCII -Value @('agent: {agent}', 'purpose: {purpose}',
  ('start: ' + (Get-Date).ToString('o')), 'host: ' + $env:COMPUTERNAME, 'token: {token}')
$cmd = 'powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File "{keeper}" -LockDir "' + $p + '" -Token "{token}" -Heartbeat "{hb}"'
$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{{ CommandLine = $cmd }}
if ($r.ReturnValue -eq 0) {{ Add-Content -Path "$p\\owner.txt" -Encoding ASCII -Value ('pid: ' + $r.ProcessId) }}
'OK'
""")
    if out.strip().splitlines()[-1:] == ["OK"]:
        return token
    return None


def lock_heartbeat(name, token):
    hb = WIN_BENCH + rf"\host\{name}.{token}.heartbeat"
    ps(f"Set-Content -Path '{hb}' -Value 'hb'", check=False)


def lock_release(name, token):
    out = ps(f"""
$p='{LOCK_ROOT}\\{name}'
if (-not (Test-Path $p)) {{ 'GONE'; exit 0 }}
$o = Get-Content -Raw -ErrorAction SilentlyContinue "$p\\owner.txt"
if ($o -notmatch [regex]::Escape('{token}')) {{ 'NOT_OURS'; exit 0 }}
Remove-Item -Recurse -Force $p
Remove-Item -Force -ErrorAction SilentlyContinue '{WIN_BENCH}\\host\\{name}.{token}.heartbeat'
'RELEASED'
""")
    return out.strip()
