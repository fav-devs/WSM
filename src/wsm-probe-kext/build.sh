#!/bin/bash
# Build WsmProbe.kext ON the macOS guest over ssh, prove its symbols resolve, and copy it back to Windows.
# usage (Git Bash on the Windows host):  bash src/wsm-probe-kext/build.sh [output dir on Windows]
#
# Guest rules this script keeps: compile + inspect only. It writes only under /tmp/wsmprobe-build on the guest, never
# loads anything (no kextload / kmutil load), uses no sudo, edits no system file and restarts nothing.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-${TMP:-/tmp}/wsmprobe-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"   # "C:/..." would make scp/tar treat C: as a host
HOST="${WSM_SSH_HOST:-wsm}"
B=/tmp/wsmprobe-build

mkdir -p "$OUT"
tar -C "$HERE" -cf - WsmProbe.cpp WsmProbe.hpp kmod_info.c Info.plist | \
    ssh "$HOST" "rm -rf $B && mkdir -p $B/src && tar -C $B/src -xf -"

ssh "$HOST" "bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsmprobe-build
cd "$B"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
KH="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
CFLAGS=(-arch x86_64 -isysroot "$SDK" -mmacosx-version-min=26.5
        -mkernel -nostdinc -nostdlibinc -I "$KH" -I "$KH/../PrivateHeaders"
        -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
        -O2 -g -Wall -Wno-unused-parameter -fno-builtin -fno-common -fno-stack-protector)
CXXFLAGS=("${CFLAGS[@]}" -fapple-kext -Wno-inconsistent-missing-override -Wno-deprecated-declarations -std=gnu++17 -fno-rtti -fno-exceptions -fno-asynchronous-unwind-tables)
xcrun clang   "${CFLAGS[@]}"   -c src/kmod_info.c -o kmod_info.o
xcrun clang++ "${CXXFLAGS[@]}" -c src/WsmProbe.cpp -o WsmProbe.o
rm -rf WsmProbe.kext
mkdir -p WsmProbe.kext/Contents/MacOS
xcrun clang++ -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=26.5 -nostdlib \
    -Xlinker -kext -Xlinker -no_data_const \
    kmod_info.o WsmProbe.o -lkmodc++ -lkmod -lcc_kext \
    -o WsmProbe.kext/Contents/MacOS/WsmProbe
cp src/Info.plist WsmProbe.kext/Contents/Info.plist
plutil -lint WsmProbe.kext/Contents/Info.plist

echo "--- file / undefined symbols"
file WsmProbe.kext/Contents/MacOS/WsmProbe
xcrun nm -u WsmProbe.kext/Contents/MacOS/WsmProbe | wc -l | sed 's/^ */  undefined symbols: /'
echo "--- library resolution (kmutil libraries reads the installed kernel collection; inspect only, loads nothing)"
# kextlibs finds no libraries on macOS 11+ (KPI kexts ship without binaries), so use kmutil libraries.
kmutil libraries -p WsmProbe.kext --xml 2>&1 | grep -v "falling back to release"
# On 26.x kmutil prints the same per-symbol listing ("<sym> in <collection>: <library>") for --undef/--onedef/--all,
# so compare it with nm's undefined list instead of trusting the flag.
xcrun nm -u WsmProbe.kext/Contents/MacOS/WsmProbe | sort -u > undef.txt
kmutil libraries -p WsmProbe.kext --all-symbols 2>/dev/null | awk '$2 == "in" { print $1 }' | sort -u > resolved.txt
MISSING="$(comm -23 undef.txt resolved.txt)"
if [ -n "$MISSING" ]; then
    echo "UNRESOLVED SYMBOLS:"; echo "$MISSING"; exit 1
fi
echo "all $(wc -l < undef.txt | tr -d ' ') undefined symbols resolve against the installed kernel collection"
tar -czf WsmProbe.kext.tgz WsmProbe.kext
GUEST

scp -q "$HOST:$B/WsmProbe.kext.tgz" "$OUT/"
rm -rf "$OUT/WsmProbe.kext"
tar -C "$OUT" -xzf "$OUT/WsmProbe.kext.tgz"
echo "BUILT: $(cd "$OUT" && pwd -W 2>/dev/null || pwd)/WsmProbe.kext"
