#!/bin/sh
# Linux runner for the WSM bus and virtual-device tests (docs/wsm-bus.md, docs/virtual-devices.md):
#   sh tests/bus/run.sh        build everything with -Wall -Wextra -Werror (+ ASan/UBSan when available) and run it
# The same .cpp files are registered in tests/CMakeLists.txt for the Windows build; here the bus test additionally links
# the real guest C core (src/wsm-guest-agent/bus) and the guest-side audio/camera cores.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
CC=${CC:-cc}
CXX=${CXX:-c++}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/wsm-bus-tests.XXXXXX")
# shellcheck disable=SC2329  # used by the trap below
cleanup() { case "$TMP" in */wsm-bus-tests.*) rm -rf -- "$TMP" ;; esac; }
trap cleanup EXIT INT TERM

SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
# shellcheck disable=SC2086
if ! echo 'int main(void){return 0;}' | $CC $SAN -x c - -o "$TMP/probe" 2>/dev/null; then SAN=""; fi
WARN="-Wall -Wextra -Werror"
INC="-I$ROOT/src/wsm-runtime/include -I$ROOT/src/wsm-runtime/include/wsm/bus -I$ROOT/src/wsm-guest-agent/bus -I$ROOT/src/wsm-guest-agent/audio -I$ROOT/src/wsm-guest-agent/camera -I$ROOT/src/wsm-guest-agent/window -I$ROOT/packaging/qemu/wsm-uvc -I$ROOT/src/wsm-runtime/include/wsm/devices/camera -I$ROOT/packaging/qemu/wsm-bt -I$ROOT/src/wsm-runtime/include/wsm/devices/bluetooth -I$HERE"
fail=0
run() { if "$@"; then :; else echo "FAILED: $*"; fail=1; fi; }

echo "== guest C cores"
GUEST_OBJS=""
# guest-side C (src/wsm-guest-agent) and the QEMU device cores (packaging/qemu): plain C, built like the Mac builds them
for f in src/wsm-guest-agent/bus/wsm_bus_ring src/wsm-guest-agent/bus/wsm_bus_core src/wsm-guest-agent/audio/wsm_audio_link \
         src/wsm-guest-agent/camera/wsm_cam_reasm src/wsm-guest-agent/window/wsm_winbus_core \
         packaging/qemu/wsm-uvc/uvc_core packaging/qemu/wsm-bt/btusb_core; do
    o="$TMP/$(basename "$f").o"
    # shellcheck disable=SC2086  # word lists on purpose
    $CC -std=c11 -O1 -g $WARN -Wconversion -Wno-sign-conversion -Wshadow $SAN $INC -c "$ROOT/$f.c" -o "$o"
    GUEST_OBJS="$GUEST_OBJS $o"
done

for t in "$HERE"/wsm_*_tests.cpp; do
    name=$(basename "$t" .cpp)
    echo "== $name"
    extra=""
    # wsm_bus_tests also builds on Windows (CMake) without the guest; *_guest_tests.cpp are Linux-only (guest C cores).
    # mini_json.hpp (shared, pre-existing) holds a vector<pair<string, Value>> inside Value: gcc and MSVC accept it,
    # clang with libstdc++ 13 does not. Tests that include it run with gcc (and MSVC in CMake) only.
    if grep -q "mini_json\|dedicated.hpp\|device_settings.hpp\|meminfo.hpp\|memory_cli.hpp\|bus_connect.hpp\|macos_sip.hpp\|macos_glass.hpp" "$t" && $CXX --version 2>/dev/null | grep -q clang; then
        echo "SKIP $name: mini_json.hpp does not build with clang + libstdc++ (pre-existing; runs with gcc)"
        continue
    fi
    case "$name" in
        wsm_bus_tests) extra="-DWSM_BUS_WITH_C_GUEST $GUEST_OBJS" ;;
        *_guest_tests) extra="$GUEST_OBJS" ;;
    esac
    # shellcheck disable=SC2086
    run $CXX -std=c++20 -O1 -g $WARN $SAN $INC "$t" $extra -o "$TMP/$name" -lpthread
    [ -x "$TMP/$name" ] && run "$TMP/$name"
done

[ "$fail" = 0 ] && echo "ALL BUS/DEVICE TESTS PASSED" || echo "SOME BUS/DEVICE TESTS FAILED"
exit "$fail"
