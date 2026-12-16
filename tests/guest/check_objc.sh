#!/bin/sh
# Syntax-checks the guest's Objective-C on Linux: clang with GNUstep's Foundation/AppKit headers plus a
# shim of the macOS-only C APIs (tests/guest/objc_shim). It finds undeclared names, a name used before
# its declaration, wrong types and the like; it is no substitute for building on a Mac. Files that use
# AppKit API GNUstep lacks (WSMCompanion.m, link_router/WSMLinkRouter.m) are not checked. A fatal error (a
# missing header) counts as an error.
#   sh tests/guest/check_objc.sh         exit 0 ok, 1 errors, 77 skipped (no clang or GNUstep headers)
# Needs: clang, libgnustep-gui-dev (apt), gcc's objc headers.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../src/wsm-guest-agent" && pwd)
GS=/usr/include/GNUstep
GCCOBJC=$(find /usr/lib/gcc -maxdepth 5 -path '*/include/objc/objc.h' 2>/dev/null | head -n 1)
if ! command -v clang >/dev/null 2>&1 || [ ! -f "$GS/AppKit/AppKit.h" ] || [ -z "$GCCOBJC" ]; then
    echo "objc check skipped: needs clang, $GS (libgnustep-gui-dev) and gcc's objc headers"
    exit 77
fi
TMP=$(mktemp -d "${TMPDIR:-/tmp}/wsm-objc.XXXXXX")
# shellcheck disable=SC2329  # used by the trap below
cleanup() { case "$TMP" in */wsm-objc.*) rm -rf -- "$TMP" ;; esac; }
trap cleanup EXIT INT TERM
# gcc's objc/ only (its other headers would shadow clang's).
cp -R "$(dirname "$GCCOBJC")" "$TMP/objc"
fail=0
for f in wsm_agent_main.m wsm_apps.m wsm_sim.m; do
    out=$TMP/out.txt
    clang -fsyntax-only -fobjc-arc -fobjc-runtime=gnustep-2.0 -fblocks -ferror-limit=0 -Wall -Wextra \
        -I"$GS" -I"$HERE/objc_shim" -I"$SRC" -idirafter "$TMP" -include CoreGraphics/CoreGraphics.h \
        "$SRC/$f" >"$out" 2>&1 || true
    # Only diagnostics in the checked file count: GNUstep's and gcc's headers are not ours.
    if grep -E "^$SRC/$f:[0-9]+:[0-9]+: (fatal error|error|warning):" "$out" >"$TMP/mine.txt"; then
        echo "objc: $f"; cat "$TMP/mine.txt"; fail=1
    else
        echo "objc ok: $f"
    fi
done
exit "$fail"
