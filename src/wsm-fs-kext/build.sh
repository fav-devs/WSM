#!/usr/bin/env bash
# Build WsmFs.kext on the macOS guest over ssh, check its symbol imports, and copy it back.
#
# Runs from the Windows host (Git Bash). Compile and inspect only: this script never loads,
# installs or signs anything, never uses sudo, and keeps every guest file under /tmp/wsmfs-build.
#
# Usage:  src/wsm-fs-kext/build.sh [ssh-host] [local-out-dir]
#         defaults: ssh-host = wsm, local-out-dir = $TEMP/wsmfs-kext-out
set -euo pipefail

HOST="${1:-wsm}"
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsmfs-kext-out}"
REMOTE=/tmp/wsmfs-build

ssh -o BatchMode=yes "$HOST" "rm -rf $REMOTE && mkdir -p $REMOTE/src"
scp -q "$HERE/WsmFs.c" "$HERE/Info.plist" "$HERE/mount_wsmfs.c" "$HOST:$REMOTE/src/"

# Everything below runs on the guest.
ssh -o BatchMode=yes "$HOST" "bash -s" <<'REMOTE_EOF'
set -euo pipefail
cd /tmp/wsmfs-build
SDK="$(xcrun --sdk macosx --show-sdk-path)"
KH="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
RT="$(dirname "$(xcrun -f clang)")/../lib/clang"
CCKEXT="$(ls "$RT"/*/lib/darwin/libclang_rt.cc_kext.a | head -1)"
TARGET=x86_64-apple-macos10.15

echo "== toolchain"
xcrun clang --version | head -1
echo "SDK: $SDK"
echo "cc_kext: $CCKEXT"

echo "== compile"
xcrun clang -target "$TARGET" -arch x86_64 \
  -std=gnu11 -O2 -g \
  -mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector \
  -mno-red-zone -msoft-float \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-cast-function-type \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
  -isysroot "$SDK" \
  -I"$KH" -I"$KH/../PrivateHeaders" \
  -c src/WsmFs.c -o WsmFs.o

echo "== link"
xcrun clang -target "$TARGET" -arch x86_64 \
  -isysroot "$SDK" \
  -nostdlib -Xlinker -kext -Xlinker -no_data_const \
  -lkmod "$CCKEXT" \
  WsmFs.o -o WsmFs

echo "== bundle"
rm -rf WsmFs.kext
mkdir -p WsmFs.kext/Contents/MacOS
cp WsmFs WsmFs.kext/Contents/MacOS/WsmFs
cp src/Info.plist WsmFs.kext/Contents/Info.plist
plutil -lint WsmFs.kext/Contents/Info.plist
# Ad-hoc signature only (OpenCore injection ignores signatures; this just removes
# "Bad code signature" noise from kmutil diagnostics). No identity, no keychain.
codesign -s - -f WsmFs.kext

echo "== mount helper (user space)"
xcrun clang -O2 -Wall -Wextra -Werror -o mount_wsmfs src/mount_wsmfs.c

echo "== inspect"
file WsmFs.kext/Contents/MacOS/WsmFs
otool -hv WsmFs.kext/Contents/MacOS/WsmFs
echo "-- undefined symbols"
nm -u WsmFs.kext/Contents/MacOS/WsmFs | tee undefined.txt
echo "-- kmod_info"
nm WsmFs.kext/Contents/MacOS/WsmFs | grep -E "kmod_info|_realmain|_antimain| T _start| T _stop" || true

echo "== kextlibs (which KPI bundles export our imports)"
set +e
kextlibs -xml -undef-symbols WsmFs.kext > kextlibs.txt 2>&1
KL=$?
set -e
cat kextlibs.txt
echo "kextlibs exit: $KL"

echo "== kmutil libraries (per-symbol: which KPI exports it, against the live boot KC)"
# --onedef-symbols: each import with the library kext that exports it.
# --undef-symbols : imports no library exports (must be empty).
# The KPI symbol sets live inside the kernel collections on macOS 11+, so the checks run
# against /System/Library/KernelCollections (read-only).
set +e
kmutil libraries -p WsmFs.kext --onedef-symbols  > kpi-map.txt 2>&1;  echo "exit $?" >> kpi-map.txt
kmutil libraries -p WsmFs.kext --xml             > kpi-xml.txt 2>&1;   echo "exit $?" >> kpi-xml.txt
set -e
echo "-- onedef";  cat kpi-map.txt
echo "-- suggested OSBundleLibraries"; cat kpi-xml.txt

# Explicit verdict: every import must be found in a public KPI (not com.apple.kpi.private,
# which only Apple-signed kexts may link against).
nm -u WsmFs.kext/Contents/MacOS/WsmFs | awk '{print $NF}' | sort -u > imports.txt
NIMP=$(wc -l < imports.txt | tr -d ' ')
NOK=0; BAD=""
while read -r sym; do
  line=$(grep -E "^[[:space:]]+${sym} in " kpi-map.txt | head -1 || true)
  if [ -z "$line" ]; then BAD="$BAD $sym(unresolved)";
  elif echo "$line" | grep -q -E "com\.apple\.kpi\.(bsd|libkern|mach|unsupported|iokit|dsep)"; then NOK=$((NOK+1));
  else BAD="$BAD $sym($(echo "$line" | sed -E 's/.*: //'))"; fi
done < imports.txt
echo "== KPI VERDICT: $NOK of $NIMP imports resolve to public KPIs"
if [ -n "$BAD" ]; then echo "!! NOT AVAILABLE TO THIRD-PARTY KEXTS:$BAD"; fi

echo "== kmutil print-diagnostics (read-only; ownership errors are expected outside /Library/Extensions)"
kmutil print-diagnostics -p WsmFs.kext -a x86_64 2>&1 || true

tar -czf WsmFs.kext.tgz WsmFs.kext mount_wsmfs
echo "built: /tmp/wsmfs-build/WsmFs.kext.tgz"
REMOTE_EOF

mkdir -p "$OUT"
for f in WsmFs.kext.tgz kpi-map.txt kpi-xml.txt kextlibs.txt; do
  scp -q "$HOST:$REMOTE/$f" "$OUT/"
done
echo "local copy: $OUT/WsmFs.kext.tgz"
