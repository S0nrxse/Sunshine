#!/usr/bin/env bash
# Sunshine-NOAH: drive the gaming PC's build and switch scripts from NOAH.
#
#   pc.sh sync                      copy noah/build/*.ps1 to D:\sunshine-noah\bin
#   pc.sh setup                     install or update the toolchain (setup-toolchain.ps1)
#   pc.sh build <ref> [args...]     build a ref (build-windows.ps1 -Ref <ref> args...)
#   pc.sh switch <stock|id> [args]  switch services (switch.ps1)
#   pc.sh status                    service status (switch.ps1 status) and locks
#   pc.sh boot <set <target>|clear|status>  keep a build/arm across reboots (boot-target.ps1)
#   pc.sh probe [args...]           running binary, encoder probe, idle RAM (probe.ps1)
#   pc.sh lock <acquire|release|status> [name] [args...]
#   pc.sh verify <build-id>         switch to a build, check it, switch back to stock
#   pc.sh ps '<PowerShell>'         run raw PowerShell on the PC
#
# Every command except 'ps' syncs the scripts first (see sync_scripts): it deploys
# the *committed* noah/build/*.ps1 of this checkout's HEAD, only if that commit is
# pushed to origin, and never replaces a newer deployed version. The deployed
# commit is recorded in D:\sunshine-noah\bin\SCRIPTS_COMMIT.
#   NOAH_SYNC_UNPUSHED=1  allow deploying a local commit that is not on origin yet
#   NOAH_SYNC_FORCE=1     replace the PC's scripts even if they are not an ancestor
# Device names come from the daFleet inventory; override with NOAH_PC_DEVICE /
# NOAH_PC_WSL. NOAH_AGENT sets the lock owner name (default: build).
set -euo pipefail

here=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
PC_DEVICE=${NOAH_PC_DEVICE:-gamingpc-windows}
PC_WSL=${NOAH_PC_WSL:-gamingpc-wsl}
FLEET_SSH_CONFIG=${FLEET_SSH_CONFIG:-$HOME/.config/dafleet/ssh_config}
AGENT=${NOAH_AGENT:-build}
BIN='D:\sunshine-noah\bin'

# Keep the PC on. Metal Bunny's powerd powers it off after ~25 idle minutes and
# cannot see SSH-only work (builds, switches), so extend the shared hold to 3 h
# whenever less than 90 min remain. Never shortens a longer hold; 'mb hold' also
# wakes the PC if it is off. NOAH_NO_HOLD=1 skips this.
keep_pc_on() {
  [ "${NOAH_NO_HOLD:-0}" = 1 ] && return 0
  command -v mb >/dev/null || return 0
  local f=${MB_STATE:-$HOME/.local/state/metal-bunny}/gamingpc-hold until=0
  [ -f "$f" ] && until=$(python3 -I -c 'import json,sys; print(int(json.load(open(sys.argv[1])).get("until", 0)))' "$f" 2>/dev/null || echo 0)
  if [ "$until" -lt $(( $(date +%s) + 5400 )) ]; then mb hold 3h >&2 || true; fi
}

# Quote one argument for PowerShell (single quotes, '' escapes).
psq() { local s=${1//\'/\'\'}; printf "'%s'" "$s"; }

# Run PowerShell on the PC; propagate the last native exit code.
pc_ps() {
  # fleet prints a sync banner on stdout; sed (always exit 0) drops it, so with
  # pipefail the pipeline's status is fleet's.
  fleet ssh "$PC_DEVICE" -- "$1; exit \$LASTEXITCODE" 2> >(sed '/^Synced managed public-key/d' >&2) |
    sed -u '/^Synced managed public-key/d'
}

# Echo -Agent $AGENT unless the arguments already name an agent.
agent_arg() { local a; for a in "$@"; do [ "$a" = -Agent ] && return 0; done; printf '%s\n' -Agent "$AGENT"; }

# Run one of the bin\*.ps1 scripts with quoted arguments.
pc_script() {
  local script=$1; shift
  local cmd="powershell -NoProfile -ExecutionPolicy Bypass -File $BIN\\$script"
  local a
  for a in "$@"; do cmd+=" $(psq "$a")"; done
  pc_ps "$cmd"
}

sync_scripts() {
  # Deploy committed scripts only, and never clobber a newer deployment: several
  # agents run pc.sh from their own checkouts, at different commits.
  local repo want have
  repo=$(git -C "$here" rev-parse --show-toplevel)
  want=$(git -C "$repo" log -1 --format=%H HEAD -- noah/build)
  if ! git -C "$repo" diff --quiet HEAD -- noah/build || [ -n "$(git -C "$repo" ls-files --others --exclude-standard -- noah/build)" ]; then
    echo "pc.sh: uncommitted noah/build changes are NOT deployed (deploying committed ${want:0:10})" >&2
  fi
  if [ -z "$(git -C "$repo" branch -r --contains "$want" 2>/dev/null)" ] && [ "${NOAH_SYNC_UNPUSHED:-0}" != 1 ]; then
    git -C "$repo" fetch -q origin 2>/dev/null || true
    if [ -z "$(git -C "$repo" branch -r --contains "$want" 2>/dev/null)" ]; then
      echo "pc.sh: ${want:0:10} is not on origin; push it first (or NOAH_SYNC_UNPUSHED=1)" >&2
      exit 3
    fi
  fi
  have=$(pc_ps "if (Test-Path '$BIN\\SCRIPTS_COMMIT') { Get-Content '$BIN\\SCRIPTS_COMMIT' -TotalCount 1 }" | tr -d '\r' | head -1)
  if [ "$have" = "$want" ]; then return 0; fi
  if [ -n "$have" ]; then
    git -C "$repo" cat-file -e "$have^{commit}" 2>/dev/null || git -C "$repo" fetch -q origin 2>/dev/null || true
    if git -C "$repo" merge-base --is-ancestor "$want" "$have" 2>/dev/null; then
      echo "pc.sh: the PC has newer scripts (${have:0:10}, this checkout ${want:0:10}); using the PC's. Pull to update." >&2
      return 0
    fi
    if ! git -C "$repo" merge-base --is-ancestor "$have" "$want" 2>/dev/null && [ "${NOAH_SYNC_FORCE:-0}" != 1 ]; then
      echo "pc.sh: the PC's scripts (${have:0:10}) are not an ancestor of ${want:0:10}; merge first (or NOAH_SYNC_FORCE=1)" >&2
      exit 3
    fi
  fi
  local tmp f
  tmp=$(mktemp -d)
  for f in $(git -C "$repo" ls-tree --name-only "$want" noah/build/ | grep '\.ps1$'); do
    git -C "$repo" show "$want:$f" > "$tmp/$(basename "$f")"
  done
  printf '%s\n' "$want" > "$tmp/SCRIPTS_COMMIT"
  pc_ps "New-Item -ItemType Directory -Force '$BIN' | Out-Null" >/dev/null
  scp -q -F "$FLEET_SSH_CONFIG" "$tmp"/* "fleet-$PC_DEVICE:D:/sunshine-noah/bin/"
  rm -rf "$tmp"
  echo "pc.sh: deployed scripts ${want:0:10} (was ${have:-none})" >&2
}

wsl_serverinfo() {
  # From WSL (mirrored networking reaches Windows services on 127.0.0.1).
  ssh "$PC_WSL" 'curl -s --max-time 5 http://127.0.0.1:47989/serverinfo'
}

verify() {
  local id=${1:?usage: pc.sh verify <build-id>}
  local held=0 rc=0 out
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
  out=$(wsl_serverinfo || true); echo "$out"
  grep -q '<hostname>' <<<"$out" || { echo "FAIL: no serverinfo XML from WSL"; rc=1; }
  echo
  echo "== probe $id (settle 60 s, sample 60 s)"
  out=$(pc_script probe.ps1 -SettleSec 60 -SampleSec 60 || true); echo "$out"
  grep -Eq '"nvenc_hevc": +true' <<<"$out" || { echo "FAIL: NVENC HEVC not found in encoder probe"; rc=1; }

  echo "== switch to stock"
  pc_script switch.ps1 stock -NoLock -Agent "$AGENT"
  echo "== WSL serverinfo (stock)"
  out=$(wsl_serverinfo || true); echo "$out"
  grep -q '<hostname>' <<<"$out" || { echo "FAIL: stock serverinfo missing from WSL"; rc=1; }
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
keep_pc_on
case $cmd in
  ps) pc_ps "${1:?usage: pc.sh ps '<PowerShell>'}" ;;
  sync) sync_scripts ;;
  setup) sync_scripts; pc_script setup-toolchain.ps1 "$@" ;;
  build) ref=${1:?usage: pc.sh build <ref> [args]}; shift; sync_scripts; mapfile -t ag < <(agent_arg "$@"); pc_script build-windows.ps1 -Ref "$ref" "${ag[@]}" "$@" ;;
  switch) sync_scripts; mapfile -t ag < <(agent_arg "$@"); pc_script switch.ps1 "${1:?usage: pc.sh switch <stock|build-id>}" "${ag[@]}" "${@:2}" ;;
  status) sync_scripts; pc_script switch.ps1 status; pc_script lock.ps1 status; pc_script boot-target.ps1 status ;;
  boot) sync_scripts; pc_script boot-target.ps1 "${1:?usage: pc.sh boot <set <target>|clear|status>}" "${@:2}" ;;
  probe) sync_scripts; pc_script probe.ps1 "$@" ;;
  lock) sync_scripts; mapfile -t ag < <(agent_arg "$@"); pc_script lock.ps1 "${1:?usage: pc.sh lock <acquire|release|status> [name]}" "${@:2}" "${ag[@]}" ;;
  verify) sync_scripts; verify "$@" ;;
  *) echo "unknown command: $cmd" >&2; exit 2 ;;
esac
