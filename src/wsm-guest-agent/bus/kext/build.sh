#!/usr/bin/env bash
# Build WsmBus.kext + libwsmbus + wsmbusctl ON the macOS dev VM over ssh (never the owner's real Mac), check that every kext
# import resolves to a public KPI, copy the result back. Same approach as src/wsm-fs-client/build.sh.
#
# usage (Git Bash on the Windows host):  src/wsm-guest-agent/bus/kext/build.sh [ssh-host] [local-out-dir]
#        defaults: ssh-host = wsmdev, out = $TEMP/wsmbus-out.  Compile + inspect only: no sudo, no load.
# Output: WsmBus.kext.tgz = WsmBus.kext/ + wsmbusctl (CLI test tool) + libwsmbus.a
set -euo pipefail
HOST="${1:-wsmdev}"
HERE="$(cd "$(dirname "$0")" && pwd)"
BUS="$HERE/.."
ROOT="$(cd "$HERE/../../../.." && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsmbus-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"
B=/tmp/wsmbus-build

mkdir -p "$OUT"
tar -C "$BUS" -cf - kext/*.cpp kext/*.hpp kext/*.c kext/Info.plist kext/stubs ./*.c ./*.h | \
    ssh -o BatchMode=yes "$HOST" "rm -rf $B && mkdir -p $B/src && tar -C $B/src -xf -"
scp -q "$ROOT/src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h" "$ROOT/src/wsm-runtime/include/wsm/bus/wsm_bus_devices.h" "$HOST:$B/src/"

ssh -o BatchMode=yes "$HOST" "bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsmbus-build
cd "$B"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
KH="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
COMMON=(-arch x86_64 -isysroot "$SDK" -mmacosx-version-min=10.15
        -mkernel -nostdinc -nostdlibinc -I "$KH" -I src -I src/kext -I src/kext/stubs
        -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
        -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter
        -fno-builtin -fno-common -fno-stack-protector -mno-red-zone -msoft-float)
CFLAGS=("${COMMON[@]}" -std=gnu11)
CXXFLAGS=("${COMMON[@]}" -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -fno-asynchronous-unwind-tables
          -Wno-inconsistent-missing-override -Wno-deprecated-declarations)
echo "== compile kext"
xcrun clang "${CFLAGS[@]}" -c src/kext/kmod_info.c -o kmod_info.o
xcrun clang "${CFLAGS[@]}" -c src/wsm_bus_ring.c -o wsm_bus_ring.o
xcrun clang "${CFLAGS[@]}" -c src/wsm_bus_core.c -o wsm_bus_core.o
for f in WsmBusPCI WsmBusUserClient WsmBusHIDDevice WsmBusBalloon; do
  xcrun clang++ "${CXXFLAGS[@]}" -c src/kext/$f.cpp -o $f.o
done
echo "== link"
rm -rf WsmBus.kext
mkdir -p WsmBus.kext/Contents/MacOS
xcrun clang++ -arch x86_64 -isysroot "$SDK" -mmacosx-version-min=10.15 -nostdlib \
    -Xlinker -kext -Xlinker -no_data_const \
    kmod_info.o wsm_bus_ring.o wsm_bus_core.o WsmBusPCI.o WsmBusUserClient.o WsmBusHIDDevice.o WsmBusBalloon.o -lkmodc++ -lkmod -lcc_kext \
    -o WsmBus.kext/Contents/MacOS/WsmBus 2>&1 | grep -v "was built for newer" || true
test -f WsmBus.kext/Contents/MacOS/WsmBus
cp src/kext/Info.plist WsmBus.kext/Contents/Info.plist
plutil -lint WsmBus.kext/Contents/Info.plist
codesign -s - -f WsmBus.kext 2>/dev/null || true

echo "== user library + CLI"
xcrun clang -O2 -Wall -Wextra -Werror -I src -c src/wsm_bus_ring.c -o u_ring.o
xcrun clang -O2 -Wall -Wextra -Werror -I src -c src/wsm_bus_client.c -o u_client.o
ar rcs libwsmbus.a u_ring.o u_client.o
xcrun clang -O2 -Wall -Wextra -Werror -I src -o wsmbusctl src/wsmbusctl.c libwsmbus.a -framework IOKit -framework CoreFoundation

echo "== imports"
xcrun nm -u WsmBus.kext/Contents/MacOS/WsmBus | awk '{print $NF}' | sort -u > undef.txt
kmutil libraries -p WsmBus.kext --all-symbols 2>/dev/null > kpi-all.txt || true
awk '$2 == "in" { print $1 }' kpi-all.txt | sort -u > resolved.txt
MISSING="$(comm -23 undef.txt resolved.txt)"
PRIV="$(grep -E "com\.apple\.kpi\.private" kpi-all.txt || true)"
if [ -n "$MISSING" ]; then echo "!! UNRESOLVED SYMBOLS:"; echo "$MISSING"; exit 1; fi
if [ -n "$PRIV" ]; then echo "!! resolves to com.apple.kpi.private (not allowed for third-party kexts):"; echo "$PRIV"; exit 1; fi
echo "== KPI VERDICT: all $(wc -l < undef.txt | tr -d ' ') imports resolve to public KPIs"
tar -czf WsmBus.kext.tgz WsmBus.kext wsmbusctl libwsmbus.a
echo "built: $B/WsmBus.kext.tgz"
GUEST

scp -q "$HOST:$B/WsmBus.kext.tgz" "$OUT/"
echo "local copy: $OUT/WsmBus.kext.tgz  (inject into the DEV VM with packaging/qemu/virtio-fs-wsm/inject-kext.sh)"
