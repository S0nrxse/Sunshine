#!/usr/bin/env bash
# Build the NOAH stream-unlock credential provider and noah-unlock.exe with MSYS2 UCRT64 g++.
# Usage (in a UCRT64 shell): ./build.sh <output-dir>
# Both binaries are 64-bit and fully static: they import only Windows system DLLs.
set -euo pipefail
cd "$(dirname "$0")"
out=${1:?output directory}
mkdir -p "$out"
flags=(-std=c++20 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -static -static-libgcc -static-libstdc++ -s)
g++ "${flags[@]}" -shared -o "$out/noah-unlock-provider.dll" provider.cpp common.cpp provider.def \
  -lsecur32 -ladvapi32 -lole32 -luuid -lwtsapi32
g++ "${flags[@]}" -municode -o "$out/noah-unlock.exe" noah-unlock.cpp common.cpp -ladvapi32 -lwtsapi32
for f in noah-unlock-provider.dll noah-unlock.exe; do
  echo "== $f: $(objdump -f "$out/$f" | sed -n 's/.*file format //p')"
  objdump -p "$out/$f" | sed -n 's/^\s*DLL Name: /  imports /p'
done
objdump -p "$out/noah-unlock-provider.dll" | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p'
# Refuse MinGW runtime DLLs: LogonUI must not depend on anything outside System32.
if objdump -p "$out"/*.dll "$out"/*.exe | grep -iE 'DLL Name: (lib|zlib|msys)'; then
  echo "non-system DLL import found" >&2
  exit 1
fi
sha256sum "$out"/noah-unlock-provider.dll "$out"/noah-unlock.exe
