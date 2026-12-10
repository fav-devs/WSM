#!/usr/bin/env bash
# Link-only KPI probe for the next steps (cluster/UBC/buf/name cache/IOPCIDevice).
# Builds a throw-away kext in /tmp/wsmfs-build/probe on the guest and asks
# `kmutil libraries` which library exports each referenced symbol. Never loads anything,
# never uses sudo.
#
# Usage: src/wsm-fs-kext/probe/probe.sh [ssh-host]
set -euo pipefail
HOST="${1:-wsm}"
HERE="$(cd "$(dirname "$0")" && pwd)"
REMOTE=/tmp/wsmfs-build/probe

ssh -o BatchMode=yes "$HOST" "rm -rf $REMOTE && mkdir -p $REMOTE"
scp -q "$HERE/kpi_probe.c" "$HERE/kpi_probe_iokit.cpp" "$HOST:$REMOTE/"

ssh -o BatchMode=yes "$HOST" "bash -s" <<'REMOTE_EOF'
set -euo pipefail
cd /tmp/wsmfs-build/probe
SDK="$(xcrun --sdk macosx --show-sdk-path)"
KH="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
CCKEXT="$(ls "$(dirname "$(xcrun -f clang)")"/../lib/clang/*/lib/darwin/libclang_rt.cc_kext.a | head -1)"
T=x86_64-apple-macos10.15
COMMON=(-target $T -arch x86_64 -O1 -mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector
        -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -isysroot "$SDK" -I"$KH" -w)
xcrun clang "${COMMON[@]}" -std=gnu11 -c kpi_probe.c -o kpi_probe.o
xcrun clang++ "${COMMON[@]}" -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -c kpi_probe_iokit.cpp -o kpi_probe_iokit.o
xcrun clang++ -target $T -arch x86_64 -isysroot "$SDK" -nostdlib -Xlinker -kext -Xlinker -no_data_const \
  -lkmodc++ -lkmod "$CCKEXT" kpi_probe.o kpi_probe_iokit.o -o WsmFsKpiProbe 2>&1 | grep -v "built for newer" || true
mkdir -p WsmFsKpiProbe.kext/Contents/MacOS
cp WsmFsKpiProbe WsmFsKpiProbe.kext/Contents/MacOS/
cat > WsmFsKpiProbe.kext/Contents/Info.plist <<'PL'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>WsmFsKpiProbe</string>
<key>CFBundleIdentifier</key><string>com.wsm.kext.WsmFsKpiProbe</string>
<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
<key>CFBundleName</key><string>WsmFsKpiProbe</string>
<key>CFBundlePackageType</key><string>KEXT</string>
<key>CFBundleVersion</key><string>1.0.0</string>
<key>CFBundleShortVersionString</key><string>1.0.0</string>
</dict></plist>
PL
nm -u WsmFsKpiProbe.kext/Contents/MacOS/WsmFsKpiProbe | awk '{print $NF}' | sort -u > imports.txt
kmutil libraries -p WsmFsKpiProbe.kext --onedef-symbols > found.txt 2>&1 || true
kmutil libraries -p WsmFsKpiProbe.kext --xml > xml.txt 2>&1 || true
echo "symbol -> exporting library (MISSING = no kext library exports it)"
while read -r s; do
  l=$(grep -E "^[[:space:]]+${s} in " found.txt | head -1 | sed -E 's/.*: //' || true)
  printf '%-70s %s\n' "$s" "${l:-MISSING}"
done < imports.txt
echo "-- suggested OSBundleLibraries"; cat xml.txt
REMOTE_EOF
