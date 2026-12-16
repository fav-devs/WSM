#!/bin/sh
# Syntax-check the Mac-side sources (WsmBus.kext, libwsmbus, wsmbusctl, the WSM Audio plug-in) on Linux with clang against
# a macOS SDK. Catches API misuse the stub headers of tests/guest cannot (this is how the protected closeGate() call was
# found). Not a build: linking needs the dev VM (kext/build.sh, audio/build.sh).
#   MACOS_SDK=/path/to/MacOSX11.3.sdk sh tests/bus/macos-sdk-check.sh
# Skips (exit 0) when MACOS_SDK is not set. Use a macOS 12+ SDK (checked with 15.5: clean). With an older SDK, two kext calls that exist only in newer
# SDKs are expected and ignored: IOPCIDevice::setBusLeadEnable and IOPCIDevice::configureInterrupts (macOS 12+).
set -eu
[ -n "${MACOS_SDK:-}" ] || { echo "macos-sdk-check: MACOS_SDK not set, skipped"; exit 0; }
[ -d "$MACOS_SDK/System/Library/Frameworks/Kernel.framework" ] || { echo "not an SDK: $MACOS_SDK" >&2; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
K="$MACOS_SDK/System/Library/Frameworks/Kernel.framework/Headers"
INC="-I$ROOT/src/wsm-runtime/include/wsm/bus -I$ROOT/src/wsm-guest-agent/memory -I$ROOT/src/wsm-guest-agent/bus -I$ROOT/src/wsm-guest-agent/bus/kext -I$ROOT/src/wsm-guest-agent/audio -I$ROOT/src/wsm-guest-agent/camera"
T="-target x86_64-apple-macos11"
fail=0
known='setBusLeadEnable|configureInterrupts'
check() {   # $1 = label, rest = clang args; prints our own diagnostics only
    label=$1; shift
    out=$(clang "$@" 2>&1 | grep -E "^$ROOT/.*(error|warning)" | grep -Ev "$known" || true)
    if [ -n "$out" ]; then echo "$out"; echo "FAIL: $label"; fail=1; else echo "ok: $label"; fi
}
for f in "$ROOT"/src/wsm-guest-agent/bus/kext/*.cpp; do
    # shellcheck disable=SC2086  # word lists on purpose
    check "kext $(basename "$f")" $T -nostdinc -isystem "$K" -isystem "$K/libkern" -fsyntax-only -DKERNEL -DAPPLE -DNeXT \
        -fno-builtin -fno-common -mkernel -x c++ -std=gnu++17 -fapple-kext -fno-rtti -fno-exceptions -Wall -Wextra \
        -Wno-macro-redefined -Wno-deprecated-declarations -Wno-inconsistent-missing-override $INC "$f"
done
for f in "$ROOT"/src/wsm-guest-agent/bus/kext/kmod_info.c "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_core.c "$ROOT"/src/wsm-guest-agent/bus/wsm_bus_ring.c; do
    # shellcheck disable=SC2086
    check "kernel C $(basename "$f")" $T -nostdinc -isystem "$K" -isystem "$K/libkern" -fsyntax-only -DKERNEL -DAPPLE -DNeXT \
        -fno-builtin -fno-common -mkernel -std=gnu11 -Wall -Wextra -Wno-macro-redefined $INC "$f"
done
for f in memory/wsm_memd_mac.c memory/wsm_memd_core.c memory/wsm_mem_policy.c bus/wsm_bus_client.c bus/wsmbusctl.c audio/wsm_audio_link.c audio/wsm_audio_plugin.c camera/wsm_cam_reasm.c; do
    # shellcheck disable=SC2086
    check "user $f" $T -isysroot "$MACOS_SDK" -std=c11 -fsyntax-only -Wall -Wextra -Wshadow $INC "$ROOT/src/wsm-guest-agent/$f"
done
if [ -f "$MACOS_SDK/System/Library/Frameworks/CoreMediaIO.framework/Headers/CMIOExtension.h" ]; then
    for f in camera/extension/WsmCameraExtension.m camera/extension/WsmCameraActivator.m; do
        # shellcheck disable=SC2086
        check "objc $f" -target x86_64-apple-macos13 -isysroot "$MACOS_SDK" -x objective-c -fobjc-arc -fsyntax-only -Wall -Wextra \
            -Wno-unused-parameter $INC "$ROOT/src/wsm-guest-agent/$f"
    done
else
    echo "skipped: camera extension (needs a macOS 12.3+ SDK for CMIOExtension.h)"
fi
[ "$fail" = 0 ] && echo "MACOS SDK CHECK PASSED" || echo "MACOS SDK CHECK FAILED"
exit "$fail"
