#!/usr/bin/env bash
# Sunshine-NOAH stream unlock: build, install and test the credential provider on the gaming PC, from NOAH.
#
#   pc-unlock.sh build                    build the committed noah/unlock/provider of HEAD on the PC
#                                         -> D:\sunshine-noah\unlock\builds\<sha10> (takes cpu-heavy)
#   pc-unlock.sh install <sha10>          install.ps1 install -From that build (copies to Program Files, registers)
#   pc-unlock.sh uninstall [-ClearSecret] unregister and delete the files (and the stored credential)
#   pc-unlock.sh status                   install.ps1 status (never shows the secret)
#   pc-unlock.sh set-secret <user> <file> send <file> (the password, nothing else) over SSH stdin to
#                                         'noah-unlock set <user>'; the password never appears in a command line
#   pc-unlock.sh state                    console session state as SYSTEM sees it
#   pc-unlock.sh signal [seconds]         'noah-unlock signal' as SYSTEM (what Sunshine does)
#   pc-unlock.sh lock                     lock the console session (LockWorkStation as the console user)
#   pc-unlock.sh log [lines]              tail C:\ProgramData\NOAH\stream-unlock\provider.log
#
# Device names come from the daFleet inventory; override with NOAH_PC_DEVICE.
set -euo pipefail

here=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
repo=$(git -C "$here" rev-parse --show-toplevel)
FLEET_SSH_CONFIG=${FLEET_SSH_CONFIG:-$HOME/.config/dafleet/ssh_config}
HOST=fleet-${NOAH_PC_DEVICE:-gamingpc-windows}
SSH=(ssh -F "$FLEET_SSH_CONFIG" -o BatchMode=yes -o ServerAliveInterval=15 "$HOST")
ROOT='D:\sunshine-noah\unlock'
DEST='C:\Program Files\NOAH\stream-unlock'
EXE="$DEST\\noah-unlock.exe"
AGENT=${NOAH_AGENT:-unlock}

# Run PowerShell on the PC (the fleet host's default shell is cmd); exit with its exit code.
ps() {
  local enc
  enc=$(printf '%s' "\$ProgressPreference='SilentlyContinue'; \$ErrorActionPreference='Stop'
$1" | iconv -f utf-8 -t utf-16le | base64 -w0)
  "${SSH[@]}" powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand "$enc" < /dev/null
}

# PowerShell that runs "<exe> <args>" as SYSTEM through a one-off scheduled task, prints its output
# and exits with its exit code.
as_system() {
  local exe=$1 args=$2 timeout=${3:-120}
  ps "
\$name = 'NOAH-unlock-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
\$out = 'C:\\ProgramData\\NOAH\\stream-unlock\\' + \$name + '.txt'
New-Item -ItemType Directory -Force 'C:\\ProgramData\\NOAH\\stream-unlock' | Out-Null
\$a = New-ScheduledTaskAction -Execute 'cmd.exe' -Argument ('/c \"\"' + '$exe' + '\" $args > \"' + \$out + '\" 2>&1\"')
\$p = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
\$s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Seconds $timeout)
Register-ScheduledTask -TaskName \$name -Action \$a -Principal \$p -Settings \$s | Out-Null
try {
  Start-ScheduledTask -TaskName \$name
  \$t0 = Get-Date
  do { Start-Sleep -Milliseconds 500; \$i = Get-ScheduledTaskInfo -TaskName \$name }
  while (((Get-ScheduledTask -TaskName \$name).State -eq 'Running' -or \$i.LastTaskResult -eq 267011) -and ((Get-Date) - \$t0).TotalSeconds -lt ($timeout + 15))
  if (Test-Path \$out) { Get-Content \$out; Remove-Item \$out -Force }
  \$code = \$i.LastTaskResult
} finally { Unregister-ScheduledTask -TaskName \$name -Confirm:\$false }
exit \$code"
}

cmd=${1:-}
shift || true
case "$cmd" in
  build)
    sha=$(git -C "$repo" log -1 --format=%H HEAD -- noah/unlock/provider)
    id=${sha:0:10}
    if ! git -C "$repo" diff --quiet HEAD -- noah/unlock/provider; then
      echo "pc-unlock.sh: uncommitted provider changes are NOT built (building committed $id)" >&2
    fi
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/src"
    for f in $(git -C "$repo" ls-tree --name-only "$sha" noah/unlock/provider/); do
      git -C "$repo" show "$sha:$f" > "$tmp/src/$(basename "$f")"
    done
    ps "New-Item -ItemType Directory -Force '$ROOT\\src-$id','$ROOT\\builds' | Out-Null; Get-ChildItem '$ROOT\\src-$id' | Remove-Item -Force" >/dev/null
    scp -q -F "$FLEET_SSH_CONFIG" -o BatchMode=yes "$tmp"/src/* "$HOST:D:/sunshine-noah/unlock/src-$id/"
    ps "
& powershell -NoProfile -File D:\\sunshine-noah\\bin\\lock.ps1 acquire cpu-heavy -Agent $AGENT -Purpose 'stream-unlock provider build $id' -WaitMinutes 60
if (\$LASTEXITCODE) { throw 'cpu-heavy lock not acquired' }
try {
  \$env:MSYSTEM = 'UCRT64'; \$env:CHERE_INVOKING = '1'
  Set-Location '$ROOT\\src-$id'
  & D:\\msys64\\usr\\bin\\bash.exe -lc \"./build.sh /d/sunshine-noah/unlock/builds/$id\"
  \$code = \$LASTEXITCODE
} finally { & powershell -NoProfile -File D:\\sunshine-noah\\bin\\lock.ps1 release cpu-heavy -Agent $AGENT }
if (\$code) { throw \"build failed (\$code)\" }
\"built $ROOT\\builds\\$id from commit $sha\""
    ;;
  install)
    id=${1:?build id}
    scp -q -F "$FLEET_SSH_CONFIG" -o BatchMode=yes "$here/install.ps1" "$HOST:D:/sunshine-noah/unlock/install.ps1"
    ps "& powershell -NoProfile -ExecutionPolicy Bypass -File '$ROOT\\install.ps1' install -From '$ROOT\\builds\\$id'; exit \$LASTEXITCODE"
    ;;
  uninstall)
    scp -q -F "$FLEET_SSH_CONFIG" -o BatchMode=yes "$here/install.ps1" "$HOST:D:/sunshine-noah/unlock/install.ps1"
    ps "& powershell -NoProfile -ExecutionPolicy Bypass -File '$ROOT\\install.ps1' uninstall $*; exit \$LASTEXITCODE"
    ;;
  status)
    ps "& powershell -NoProfile -ExecutionPolicy Bypass -File '$ROOT\\install.ps1' status; exit \$LASTEXITCODE"
    ;;
  set-secret)
    user=${1:?user}; file=${2:?password file}
    [[ $user =~ ^[A-Za-z0-9._-]+$ ]] || { echo "invalid user name" >&2; exit 2; }
    [ -r "$file" ] || { echo "cannot read $file" >&2; exit 2; }
    # cmd is the remote shell: the exe reads the password from the SSH channel's stdin.
    "${SSH[@]}" "\"$EXE\" set $user" < "$file"
    ;;
  state)
    as_system "$EXE" state 60
    ;;
  signal)
    secs=${1:-45}
    [[ $secs =~ ^[0-9]+$ ]] || { echo "seconds must be a number" >&2; exit 2; }
    as_system "$EXE" "signal $secs" $((secs + 30))
    ;;
  lock)
    ps "
\$u = (Get-CimInstance Win32_ComputerSystem).UserName
if (-not \$u) { 'no console user: nothing to lock'; exit 1 }
\$name = 'NOAH-unlock-lock-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
\$a = New-ScheduledTaskAction -Execute 'rundll32.exe' -Argument 'user32.dll,LockWorkStation'
\$p = New-ScheduledTaskPrincipal -UserId \$u -LogonType Interactive
Register-ScheduledTask -TaskName \$name -Action \$a -Principal \$p | Out-Null
try { Start-ScheduledTask -TaskName \$name; Start-Sleep -Seconds 3 } finally { Unregister-ScheduledTask -TaskName \$name -Confirm:\$false }
'lock requested'"
    ;;
  log)
    ps "Get-Content 'C:\\ProgramData\\NOAH\\stream-unlock\\provider.log' -Tail ${1:-40}"
    ;;
  *)
    sed -n '2,17p' "$0"
    exit 2
    ;;
esac
