#!/bin/sh
# Fetch the bench client's pinned third-party sources into client/third_party (gitignored).
#
# moonlight-common-c: the exact commit that moonlight-qt v6.2.0 pins as its submodule
#   (github.com/moonlight-stream/moonlight-qt, tree v6.2.0, path moonlight-common-c/moonlight-common-c),
#   so FEC status feedback, loss stats, RFI and IDR behavior match the owner's client.
# moonlight-embedded: only libgamestream (pairing, serverinfo, launch/quit over HTTP/S).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tp="$here/third_party"
COMMON_C_REPO=https://github.com/moonlight-stream/moonlight-common-c.git
COMMON_C_SHA=f900dd4767759c7b9d0e93bcea666b55c69ea62f
EMBEDDED_REPO=https://github.com/moonlight-stream/moonlight-embedded.git
EMBEDDED_SHA=33142e58ebd576085a076f4ce24881d20b3c4ef5

fetch() { # dir repo sha [submodules]
  if [ ! -d "$tp/$1/.git" ]; then git clone -q "$2" "$tp/$1"; fi
  git -C "$tp/$1" fetch -q origin
  git -C "$tp/$1" checkout -q --detach "$3"
  if [ "${4:-}" = submodules ]; then git -C "$tp/$1" submodule update -q --init --recursive; fi
  got=$(git -C "$tp/$1" rev-parse HEAD)
  [ "$got" = "$3" ] || { echo "pin mismatch for $1: $got" >&2; exit 1; }
  echo "$1 $got"
}
mkdir -p "$tp"
fetch moonlight-common-c "$COMMON_C_REPO" "$COMMON_C_SHA" submodules
fetch moonlight-embedded "$EMBEDDED_REPO" "$EMBEDDED_SHA"
# Diagnostic variant (CMake -DNOAH_MLC_VARIANT=fix): a copy of the pinned moonlight-common-c with
# patches/mlc-recovered-shard-length.patch applied. Recreated each time from the pinned tree.
rm -rf "$tp/moonlight-common-c-fix"
cp -a "$tp/moonlight-common-c" "$tp/moonlight-common-c-fix"
git -C "$tp/moonlight-common-c-fix" apply "$here/patches/mlc-recovered-shard-length.patch"
echo "moonlight-common-c-fix $(git -C "$tp/moonlight-common-c-fix" rev-parse HEAD) + mlc-recovered-shard-length.patch"
