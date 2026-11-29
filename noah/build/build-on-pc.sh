#!/usr/bin/env bash
# Build a git ref of Sunshine-NOAH on the gaming PC. Same as: pc.sh build <ref> [args]
#   noah/build/build-on-pc.sh noah/main
#   noah/build/build-on-pc.sh v2026.914.233613
#   noah/build/build-on-pc.sh noah/abr -Tests
set -euo pipefail
exec "$(cd "$(dirname "$(readlink -f "$0")")" && pwd)/pc.sh" build "$@"
