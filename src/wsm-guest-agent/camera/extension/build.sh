#!/usr/bin/env bash
# Build "WSM Camera.app" (activator + CMIO system extension) ON the macOS dev VM over ssh (never the owner's real Mac).
# Signing: WSM_SIGN_IDENTITY (+ WSM_TEAM_ID for a Developer ID build) or the self-signed "WSM Dev Signing" identity.
# A self-signed build only activates in system-extension developer mode, which needs SIP off: see
# docs/virtual-devices.md, "Camera". The default WSM camera path is the QEMU UVC device and needs none of this.
#
# usage (Git Bash on the Windows host):  src/wsm-guest-agent/camera/extension/build.sh [ssh-host] [local-out-dir]
set -euo pipefail
HOST="${1:-wsmdev}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsmcamera-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"
B=/tmp/wsmcamera-build
mkdir -p "$OUT"
ssh -o BatchMode=yes "$HOST" "rm -rf $B && mkdir -p $B/src"
scp -q "$HERE"/*.m "$HERE"/*.plist "$HERE"/*.entitlements \
    "$ROOT"/src/wsm-guest-agent/camera/wsm_cam_reasm.[ch] \
    "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_ring.[ch] "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_client.[ch] \
    "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_uc.h \
    "$ROOT"/src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h "$ROOT"/src/wsm-runtime/include/wsm/bus/wsm_bus_devices.h \
    "$HOST:$B/src/"
ssh -o BatchMode=yes "$HOST" "WSM_TEAM_ID='${WSM_TEAM_ID:-}' WSM_SIGN_IDENTITY='${WSM_SIGN_IDENTITY:-}' bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsmcamera-build
cd "$B"
APP="WSM Camera.app"
EXT="$APP/Contents/Library/SystemExtensions/com.wsm.camera.extension.systemextension"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$EXT/Contents/MacOS"
CF=(-arch x86_64 -mmacosx-version-min=13.0 -O2 -g -Wall -Wextra -Wno-unused-parameter -Werror -I src)
xcrun clang "${CF[@]}" -fobjc-arc -o "$EXT/Contents/MacOS/com.wsm.camera.extension" src/WsmCameraExtension.m \
    src/wsm_cam_reasm.c src/wsm_bus_ring.c src/wsm_bus_client.c \
    -framework CoreMediaIO -framework CoreMedia -framework CoreVideo -framework Foundation -framework IOKit
xcrun clang "${CF[@]}" -fobjc-arc -o "$APP/Contents/MacOS/WSM Camera" src/WsmCameraActivator.m \
    -framework Foundation -framework SystemExtensions
cp src/Extension-Info.plist "$EXT/Contents/Info.plist"
cp src/App-Info.plist "$APP/Contents/Info.plist"
if [ -n "${WSM_TEAM_ID}" ]; then
    /usr/libexec/PlistBuddy -c "Set :CMIOExtension:CMIOExtensionMachServiceName ${WSM_TEAM_ID}.com.wsm.camera.extension" "$EXT/Contents/Info.plist"
fi
plutil -lint "$EXT/Contents/Info.plist" "$APP/Contents/Info.plist"
ident="${WSM_SIGN_IDENTITY}"
KC="$HOME/Library/Keychains/wsmsign.keychain-db"
if [ -z "$ident" ] && [ -f "$KC" ]; then
    PASSFILE="$HOME/Library/Application Support/WSM/wsmsign.pass"
    [ -f "$PASSFILE" ] && security unlock-keychain -p "$(cat "$PASSFILE")" "$KC"
    ident=$(security find-identity -p codesigning "$KC" | awk '/"WSM Dev Signing"/ {print $2; exit}')
fi
[ -n "$ident" ] || ident=-
# inside out: extension first, then the app (hardened runtime: required for notarization)
codesign --force --options runtime -s "$ident" --entitlements src/WsmCamera.entitlements "$EXT"
codesign --force --options runtime -s "$ident" --entitlements src/Activator.entitlements "$APP"
codesign --verify --deep --strict "$APP" && echo "signature ok ($ident)"
tar -czf WSMCamera.app.tgz "$APP"
GUEST
scp -q "$HOST:$B/WSMCamera.app.tgz" "$OUT/"
echo "built: $OUT/WSMCamera.app.tgz  (on the VM: copy to /Applications, run 'WSM Camera', see docs/virtual-devices.md)"
