#!/usr/bin/env bash
# Build WsmFsClient.kext ON the macOS guest over ssh, prove every import resolves to a public KPI, copy it back.
#
# usage (Git Bash on the Windows host):  src/wsm-fs-client/build.sh [ssh-host] [local-out-dir]
#        defaults: ssh-host = wsmdev, out = $TEMP/wsmfs-client-out.   SELFTEST=0 builds without the in-memory fake host.
# Compile + inspect only: no sudo, no load, everything on the guest under /tmp/wsmfsc-build.
# Output: WsmFsClient.kext.tgz = WsmFsClient.kext/ + mount_wsmfs + wsmfs_check (pattern checker for the self-test).
set -euo pipefail
HOST="${1:-wsmdev}"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsmfs-client-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"
SELFTEST="${SELFTEST:-1}"
B=/tmp/wsmfsc-build

mkdir -p "$OUT"
(cd "$HERE" && tar -cf - *.c *.cpp *.h *.hpp Info.plist tools) | \
    ssh -o BatchMode=yes "$HOST" "rm -rf $B && mkdir -p $B/src && tar -C $B/src -xf -"
scp -q "$HERE/../wsm-fs-kext/wsm_fs_proto.h" "$HERE/../wsm-fs-kext/wsm_fs_uc.h" "$HOST:$B/src/"

ssh -o BatchMode=yes "$HOST" "SELFTEST=$SELFTEST bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsmfsc-build
cd "$B"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
KH="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
COMMON=(-arch x86_64 -isysroot "$SDK" -mmacosx-version-min=10.15
        -mkernel -nostdinc -nostdlibinc -I "$KH" -I "$KH/../PrivateHeaders" -I src
        -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -DWSMFS_SELFTEST=$SELFTEST
        -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter
        -fno-builtin -fno-common -fno-stack-protector -mno-red-zone -msoft-float)
CFLAGS=("${COMMON[@]}" -std=gnu11 -Wno-cast-function-type)
CXXFLAGS=("${COMMON[@]}" -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -fno-asynchronous-unwind-tables
          -Wno-inconsistent-missing-override -Wno-deprecated-declarations)
echo "== compile (SELFTEST=$SELFTEST)"
for f in kmod_info wsmfs_chan wsmfs_fake wsmfs_vfs; do
  xcrun clang "${CFLAGS[@]}" -c src/$f.c -o $f.o
done
for f in WsmFsPCI WsmFsRevUserClient; do
  xcrun clang++ "${CXXFLAGS[@]}" -c src/$f.cpp -o $f.o
done
echo "== link"
rm -rf WsmFsClient.kext
mkdir -p WsmFsClient.kext/Contents/MacOS
xcrun clang++ -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=10.15 -nostdlib \
    -Xlinker -kext -Xlinker -no_data_const \
    kmod_info.o wsmfs_chan.o wsmfs_fake.o wsmfs_vfs.o WsmFsPCI.o WsmFsRevUserClient.o -lkmodc++ -lkmod -lcc_kext \
    -o WsmFsClient.kext/Contents/MacOS/WsmFsClient 2>&1 | grep -v "was built for newer" || true
test -f WsmFsClient.kext/Contents/MacOS/WsmFsClient
cp src/Info.plist WsmFsClient.kext/Contents/Info.plist
plutil -lint WsmFsClient.kext/Contents/Info.plist
codesign -s - -f WsmFsClient.kext 2>/dev/null || true

echo "== user tools"
xcrun clang -O2 -Wall -Wextra -Werror -I src -o mount_wsmfs src/mount_wsmfs.c
if [ -f src/tools/wsmfs_check.c ]; then xcrun clang -O2 -Wall -Wextra -Werror -o wsmfs_check src/tools/wsmfs_check.c; fi

echo "== imports"
xcrun nm -u WsmFsClient.kext/Contents/MacOS/WsmFsClient | awk '{print $NF}' | sort -u > undef.txt
kmutil libraries -p WsmFsClient.kext --all-symbols 2>/dev/null > kpi-all.txt || true
awk '$2 == "in" { print $1 }' kpi-all.txt | sort -u > resolved.txt
MISSING="$(comm -23 undef.txt resolved.txt)"
PRIV="$(grep -E "com\.apple\.kpi\.private" kpi-all.txt || true)"
echo "-- suggested OSBundleLibraries"; kmutil libraries -p WsmFsClient.kext --xml 2>&1 | grep -v "falling back" | grep -E "<key>|<string>" || true
if [ -n "$MISSING" ]; then echo "!! UNRESOLVED SYMBOLS:"; echo "$MISSING"; exit 1; fi
if [ -n "$PRIV" ]; then echo "!! resolves to com.apple.kpi.private (not allowed for third-party kexts):"; echo "$PRIV"; exit 1; fi
echo "== KPI VERDICT: all $(wc -l < undef.txt | tr -d ' ') imports resolve to public KPIs"
kmutil print-diagnostics -p WsmFsClient.kext -a x86_64 2>&1 | grep -iE "dependenc|error|warn" | head -10 || true
TOOLS="mount_wsmfs"; [ -f wsmfs_check ] && TOOLS="$TOOLS wsmfs_check"
tar -czf WsmFsClient.kext.tgz WsmFsClient.kext $TOOLS
echo "built: $B/WsmFsClient.kext.tgz"
GUEST

scp -q "$HOST:$B/WsmFsClient.kext.tgz" "$OUT/"
echo "local copy: $OUT/WsmFsClient.kext.tgz"
