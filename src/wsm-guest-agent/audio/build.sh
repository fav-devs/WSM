#!/usr/bin/env bash
# Build the "WSM Audio" HAL plug-in (WSMAudio.driver) ON the macOS dev VM over ssh (never the owner's real Mac), sign it
# with the "WSM Dev Signing" identity if the VM has one (grants/wsm-signing.sh; ad hoc otherwise), copy it back.
# Compile + sign only: installing is install.sh, run on the VM.
#
# usage (Git Bash on the Windows host):  src/wsm-guest-agent/audio/build.sh [ssh-host] [local-out-dir]
#        defaults: ssh-host = wsmdev, out = $TEMP/wsmaudio-out.   Output: WSMAudio.driver.tgz (+ install.sh next to it)
set -euo pipefail
HOST="${1:-wsmdev}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsmaudio-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"
B=/tmp/wsmaudio-build

mkdir -p "$OUT"
ssh -o BatchMode=yes "$HOST" "rm -rf $B && mkdir -p $B/src"
scp -q "$HERE"/*.c "$HERE"/*.h "$HERE/Info.plist" \
    "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_ring.c "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_ring.h \
    "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_client.c "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_client.h \
    "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_uc.h \
    "$ROOT"/src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h "$ROOT"/src/wsm-runtime/include/wsm/bus/wsm_bus_devices.h \
    "$ROOT"/src/wsm-guest-agent/grants/wsm-sign-file.sh "$HOST:$B/src/"

ssh -o BatchMode=yes "$HOST" "bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsmaudio-build
cd "$B"
D=WSMAudio.driver
rm -rf "$D"
mkdir -p "$D/Contents/MacOS"
# x86_64 only: the guest is an x86_64 Mac (QEMU/WHPX).
xcrun clang -arch x86_64 -mmacosx-version-min=11.0 -std=c11 -O2 -g -Wall -Wextra -Werror -fvisibility=hidden -I src \
    -bundle -o "$D/Contents/MacOS/WSMAudio" \
    src/wsm_audio_plugin.c src/wsm_audio_link.c src/wsm_bus_ring.c src/wsm_bus_client.c \
    -framework CoreAudio -framework CoreFoundation -framework IOKit \
    -Wl,-exported_symbol,_WsmAudio_Create
cp src/Info.plist "$D/Contents/Info.plist"
plutil -lint "$D/Contents/Info.plist"
nm -gU "$D/Contents/MacOS/WSMAudio" | grep -q "_WsmAudio_Create" || { echo "factory symbol not exported"; exit 1; }
sh src/wsm-sign-file.sh "$D" com.wsm.audio
codesign -dv "$D" 2>&1 | grep -E "Identifier|Authority|Signature" || true
tar -czf WSMAudio.driver.tgz "$D"
GUEST
scp -q "$HOST:$B/WSMAudio.driver.tgz" "$OUT/"
cp "$HERE/install.sh" "$OUT/"
echo "built: $OUT/WSMAudio.driver.tgz  (install on the VM: sudo sh install.sh WSMAudio.driver.tgz)"
