#!/bin/sh
# Linux runner for the adaptive-memory tests (docs/adaptive-memory.md):
#   sh tests/memory/run.sh     builds with -Wall -Wextra -Werror (+ ASan/UBSan when available) and runs them
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/wsm-mem-tests.XXXXXX")
# shellcheck disable=SC2329  # used by the trap below
cleanup() { case "$TMP" in */wsm-mem-tests.*) rm -rf -- "$TMP" ;; esac; }
trap cleanup EXIT INT TERM

SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
# shellcheck disable=SC2086
if ! echo 'int main(void){return 0;}' | $CC $SAN -x c - -o "$TMP/probe" 2>/dev/null; then SAN=""; fi
WARN="-Wall -Wextra -Werror -Wconversion -Wno-sign-conversion -Wshadow"
MEM="$ROOT/src/wsm-guest-agent/memory"
BUS="$ROOT/src/wsm-guest-agent/bus"
INC="-I$MEM -I$BUS -I$ROOT/src/wsm-runtime/include/wsm/bus"
# every portable source of src/wsm-guest-agent/memory (the *_mac.c files need macOS and are built by build-all.sh)
SRCS=""
for f in "$MEM"/*.c; do case "$f" in *_mac.c) ;; *) SRCS="$SRCS $f" ;; esac; done
fail=0
run() { if "$@"; then :; else echo "FAILED: $*"; fail=1; fi; }

for t in "$HERE"/test_*.c; do
    name=$(basename "$t" .c)
    echo "== $name"
    # shellcheck disable=SC2086  # word lists on purpose
    run $CC -std=c11 -O1 -g $WARN $SAN $INC "$t" $SRCS -o "$TMP/$name"
    [ -x "$TMP/$name" ] && run "$TMP/$name"
done

# libwsmbus (wsm-memd's way to the kext): type-checked against the IOKit stand-ins of tests/guest/stubs
echo "== wsm_bus_client (type check)"
# shellcheck disable=SC2086
run $CC -std=c11 -fsyntax-only $WARN -I"$ROOT/tests/guest/stubs" $INC "$BUS/wsm_bus_client.c"

# tools/whp-memprobe (Windows only): it must at least build cleanly with MinGW, where the cross compiler is installed
MINGW=${MINGW_CC:-x86_64-w64-mingw32-gcc}
if command -v "$MINGW" >/dev/null 2>&1; then
    echo "== whp_memprobe (MinGW build)"
    run "$MINGW" -O2 -Wall -Wextra -Werror -o "$TMP/whp_memprobe.exe" "$ROOT/tools/whp-memprobe/whp_memprobe.c" -lpsapi -ladvapi32
else
    echo "SKIP whp_memprobe: no $MINGW"
fi

[ "$fail" = 0 ] && echo "ALL MEMORY TESTS PASSED" || echo "SOME MEMORY TESTS FAILED"
exit "$fail"
