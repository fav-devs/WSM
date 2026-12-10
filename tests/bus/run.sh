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
INC="-I$ROOT/src/wsm-runtime/include -I$ROOT/src/wsm-runtime/include/wsm/bus -I$ROOT/src/wsm-guest-agent/bus -I$HERE"
fail=0
run() { if "$@"; then :; else echo "FAILED: $*"; fail=1; fi; }

echo "== guest C core"
for f in wsm_bus_ring wsm_bus_core; do
    # shellcheck disable=SC2086  # word lists on purpose
    $CC -std=c11 -O1 -g $WARN -Wconversion -Wno-sign-conversion -Wshadow $SAN $INC -c "$ROOT/src/wsm-guest-agent/bus/$f.c" -o "$TMP/$f.o"
done

for t in "$HERE"/wsm_*_tests.cpp; do
    name=$(basename "$t" .cpp)
    echo "== $name"
    extra=""
    [ "$name" = wsm_bus_tests ] && extra="-DWSM_BUS_WITH_C_GUEST $TMP/wsm_bus_ring.o $TMP/wsm_bus_core.o"
    # shellcheck disable=SC2086
    run $CXX -std=c++20 -O1 -g $WARN $SAN $INC "$t" $extra -o "$TMP/$name" -lpthread
    [ -x "$TMP/$name" ] && run "$TMP/$name"
done

[ "$fail" = 0 ] && echo "ALL BUS/DEVICE TESTS PASSED" || echo "SOME BUS/DEVICE TESTS FAILED"
exit "$fail"
