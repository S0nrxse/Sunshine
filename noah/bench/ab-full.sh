#!/usr/bin/env bash
# Full GOALS A/B (noah/bench/results/ab-20261128.md, task 5). Needs a user logged in at the PC console
# with the desktop unlocked (Sunshine will not launch the NOAH Bench app otherwise). Run from NOAH in a
# noah/bench checkout. Each step is one run.py session (its own service lock, apps.json restore and
# stock-config hash check); it stops at the first failed session. About 4.5 h in total.
set -uo pipefail
cd "$(dirname "$(readlink -f "$0")")/../.."
R="python3 noah/bench/run.py"
st=$(gamingpc status 2>/dev/null)
if ! grep -q '^console_user: .\+' <<<"$st"; then echo "nobody is logged in at the PC console; not starting" >&2; exit 2; fi
console_user() { gamingpc status 2>/dev/null | sed -n 's/^console_user: *//p'; }
# Run one session; if the console session goes away (2 checks in a row, 60 s apart), interrupt it
# (SIGTERM: run.py's finally block restores apps.json, switches to stock and releases the lock), then clean up.
step() {
  echo "=== $(date +%H:%M:%S) $*"
  "$@" & local pid=$! miss=0
  while kill -0 "$pid" 2>/dev/null; do
    for _ in $(seq 1 12); do kill -0 "$pid" 2>/dev/null || break; sleep 5; done
    kill -0 "$pid" 2>/dev/null || break
    if [ -z "$(console_user)" ]; then miss=$((miss + 1)); else miss=0; fi
    if [ "$miss" -ge 2 ]; then
      echo "=== $(date +%H:%M:%S) console session gone: stopping the session and restoring stock"
      kill -TERM "$pid"; wait "$pid"
      $R cleanup --down --arms
      exit 4
    fi
  done
  wait "$pid"; local rc=$?
  echo "=== rc=$rc"; [ $rc -eq 0 ] || exit $rc
}
idle_ok() {  # the owner is not using the PC: no stream, console input idle >= 5 min
  local s idle; s=$(gamingpc status 2>/dev/null)
  grep -q '^sunshine_streaming: True' <<<"$s" && return 1
  idle=$(sed -n 's/^console_input_idle_min: *//p' <<<"$s")
  [[ "$idle" =~ ^[0-9.]+$ ]] && awk -v i="$idle" 'BEGIN{exit !(i>=5)}'
}
for _ in $(seq 1 60); do idle_ok && break; echo "$(date +%H:%M:%S) console in use; waiting"; sleep 60; done
idle_ok || { echo "the console stayed in use for 60 min; not starting" >&2; exit 3; }
step $R run --arms base,abr --profiles P0,P1,P2,P3,P4,P5 --reps 3                    # 48 runs, ~2.4 h
step $R run --arms base,abr-pace100,abr-pace200 --profiles P2,P3 --reps 3            # 18 runs, ~1 h
step $R run --arms stock --profiles P0,P1,P2,P3,P4,P5 --reps 1                       # 8 runs, ~25 min
step $R run --arms abr --profiles P2 --reps 1 --seconds 1800 --bitrate 20000         # 30 min soak
