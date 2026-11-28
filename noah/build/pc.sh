#!/usr/bin/env bash
# Sunshine-NOAH: drive the gaming PC's build and switch scripts from NOAH.
#
#   pc.sh sync                      copy noah/build/*.ps1 to D:\sunshine-noah\bin
#   pc.sh setup                     install or update the toolchain (setup-toolchain.ps1)
#   pc.sh build <ref> [args...]     build a ref (build-windows.ps1 -Ref <ref> args...)
#   pc.sh switch <stock|id> [args]  switch services (switch.ps1)
#   pc.sh status                    service status (switch.ps1 status) and locks
#   pc.sh probe [args...]           running binary, encoder probe, idle RAM (probe.ps1)
#   pc.sh lock <acquire|release|status> [name] [args...]
#   pc.sh verify <build-id>         switch to a build, check it, switch back to stock
#   pc.sh ps '<PowerShell>'         run raw PowerShell on the PC
#
# Every command except 'ps' syncs the scripts first, so the PC runs this checkout's
# versions. Device names come from the daFleet inventory; override with
# NOAH_PC_DEVICE / NOAH_PC_WSL. NOAH_AGENT sets the lock owner name (default: build).
set -euo pipefail

here=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
PC_DEVICE=${NOAH_PC_DEVICE:-gamingpc-windows}
PC_WSL=${NOAH_PC_WSL:-gamingpc-wsl}
FLEET_SSH_CONFIG=${FLEET_SSH_CONFIG:-$HOME/.config/dafleet/ssh_config}
AGENT=${NOAH_AGENT:-build}
BIN='D:\sunshine-noah\bin'

# Quote one argument for PowerShell (single quotes, '' escapes).
psq() { local s=${1//\'/\'\'}; printf "'%s'" "$s"; }

# Run PowerShell on the PC; propagate the last native exit code.
pc_ps() {
  fleet ssh "$PC_DEVICE" -- "$1; exit \$LASTEXITCODE" 2> >(grep -v '^Synced managed public-key' >&2)
}

# Run one of the bin\*.ps1 scripts with quoted arguments.
pc_script() {
  local script=$1; shift
  local cmd="powershell -NoProfile -ExecutionPolicy Bypass -File $BIN\\$script"
  local a
  for a in "$@"; do cmd+=" $(psq "$a")"; done
  pc_ps "$cmd"
}

sync_scripts() {
  pc_ps "New-Item -ItemType Directory -Force '$BIN' | Out-Null" >/dev/null
  scp -q -F "$FLEET_SSH_CONFIG" "$here"/*.ps1 "fleet-$PC_DEVICE:D:/sunshine-noah/bin/"
}

wsl_serverinfo() {
  # From WSL (mirrored networking reaches Windows services on 127.0.0.1).
  ssh "$PC_WSL" 'curl -s --max-time 5 http://127.0.0.1:47989/serverinfo'
}

verify() {
  local id=${1:?usage: pc.sh verify <build-id>}
  local held=0 rc=0
  cleanup() {
    if [ "$held" = 1 ]; then
      echo "== cleanup: back to stock, release lock"
      pc_script switch.ps1 stock -NoLock -Agent "$AGENT" || true
      pc_script lock.ps1 release service -Agent "$AGENT" || true
    fi
  }
  trap cleanup EXIT
  echo "== lock service (waits up to 120 min if another agent holds it)"
  pc_script lock.ps1 acquire service -Agent "$AGENT" -Purpose "verify build $id" -WaitMinutes 120
  held=1

  echo "== switch to $id"
  pc_script switch.ps1 "$id" -NoLock -Agent "$AGENT"
  echo "== WSL serverinfo ($id)"
  wsl_serverinfo | tee /dev/stderr | grep -q '<hostname>' || { echo "FAIL: no serverinfo XML from WSL"; rc=1; }
  echo
  echo "== probe $id (settle 60 s, sample 60 s)"
  pc_script probe.ps1 -SettleSec 60 -SampleSec 60 | tee /dev/stderr | grep -Eq '"nvenc_hevc": +true' ||
    { echo "FAIL: NVENC HEVC not found in encoder probe"; rc=1; }

  echo "== switch to stock"
  pc_script switch.ps1 stock -NoLock -Agent "$AGENT"
  echo "== WSL serverinfo (stock)"
  wsl_serverinfo | tee /dev/stderr | grep -q '<hostname>' || { echo "FAIL: stock serverinfo missing from WSL"; rc=1; }
  echo
  echo "== probe stock, fresh start (settle 60 s, sample 60 s)"
  pc_script probe.ps1 -SettleSec 60 -SampleSec 60

  pc_script lock.ps1 release service -Agent "$AGENT"
  held=0
  trap - EXIT
  return $rc
}

cmd=${1:-}
[ -n "$cmd" ] || { sed -n '2,15p' "$0"; exit 2; }
shift
case $cmd in
  ps) pc_ps "${1:?usage: pc.sh ps '<PowerShell>'}" ;;
  sync) sync_scripts ;;
  setup) sync_scripts; pc_script setup-toolchain.ps1 "$@" ;;
  build) ref=${1:?usage: pc.sh build <ref> [args]}; shift; sync_scripts; pc_script build-windows.ps1 -Ref "$ref" -Agent "$AGENT" "$@" ;;
  switch) sync_scripts; pc_script switch.ps1 "${1:?usage: pc.sh switch <stock|build-id>}" -Agent "$AGENT" "${@:2}" ;;
  status) sync_scripts; pc_script switch.ps1 status; pc_script lock.ps1 status ;;
  probe) sync_scripts; pc_script probe.ps1 "$@" ;;
  lock) sync_scripts; pc_script lock.ps1 "${1:?usage: pc.sh lock <acquire|release|status> [name]}" "${@:2}" -Agent "$AGENT" ;;
  verify) sync_scripts; verify "$@" ;;
  *) echo "unknown command: $cmd" >&2; exit 2 ;;
esac
