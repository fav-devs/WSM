#!/bin/sh
# Platform-independent tests for the guest side (Linux CI or the macOS guest itself):
#   sh tests/guest/run-all.sh            build + run everything, exit non-zero on any failure
# Needs: a C compiler (cc/gcc/clang), SQLite headers + library, python3 (fixtures, plist checks); node 18+ for the EAS tests.
# Node.js 22+ runs the `wsm dev` helper tests. ShellCheck runs when installed; the Objective-C syntax check when clang and GNUstep's headers are. No macOS, no network, nothing outside a temp directory.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SRC=$ROOT/src/wsm-guest-agent
CC=${CC:-cc}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/wsm-guest-tests.XXXXXX")
# shellcheck disable=SC2329  # used by the trap below
cleanup() { case "$TMP" in */wsm-guest-tests.*) rm -rf -- "$TMP" ;; esac; }
trap cleanup EXIT INT TERM
fail=0
step() { printf '== %s\n' "$*"; }
run() { if "$@"; then :; else echo "FAILED: $*"; fail=1; fi; }

CFLAGS="-std=c99 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-omit-frame-pointer"
# Sanitizers are optional (not every toolchain ships them).
# shellcheck disable=SC2086  # CFLAGS is a word list on purpose
if ! echo 'int main(void){return 0;}' | $CC $CFLAGS -x c - -o "$TMP/probe" 2>/dev/null; then
    CFLAGS="-std=c99 -O1 -g -Wall -Wextra -Werror -Wno-unused-function"
fi
COMMON="$SRC/common/wsm_b64.c $SRC/common/wsm_json.c $SRC/common/wsm_outbox.c $SRC/common/wsm_hostcmd.c $SRC/common/wsm_apps.c $SRC/common/wsm_clip.c $SRC/common/wsm_ui.c $SRC/common/wsm_motion.c -lm"
NOTIFY="$SRC/notify/wsm_bplist.c $SRC/notify/wsm_notify_core.c $SRC/notify/wsm_notify_tap.c"

step "fixtures are up to date"
cp -R "$ROOT/tests/fixtures/notifications" "$TMP/fix"
python3 -I "$TMP/fix/make_fixtures.py"
for f in "$ROOT"/tests/fixtures/notifications/*.bplist "$ROOT"/tests/fixtures/notifications/*.json; do
    run cmp "$f" "$TMP/fix/$(basename "$f")"
done

step "C unit tests"
# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_common" "$HERE/test_common.c" $COMMON
run "$TMP/test_common" "$TMP"
# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_notify" "$HERE/test_notify.c" $COMMON $NOTIFY -lsqlite3
run "$TMP/test_notify" "$ROOT/tests/fixtures/notifications" "$TMP"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_apps" "$HERE/test_apps.c" "$SRC/wsm_bridge.c" $COMMON
run "$TMP/test_apps" "$TMP"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_clip" "$HERE/test_clip.c" "$SRC/wsm_bridge.c" $COMMON
run "$TMP/test_clip" "$TMP"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_ui" "$HERE/test_ui.c" $COMMON
run "$TMP/test_ui" "$TMP"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_watchdog" "$HERE/test_watchdog.c" "$SRC/watchdog/wsm_watchdog_core.c" \
    "$SRC/watchdog/wsm_watchdog_engine.c" $COMMON
run "$TMP/test_watchdog" "$ROOT/tests/fixtures/watchdog" "$TMP"
run sh "$HERE/test-trim-quiet.sh" "$ROOT" "$TMP"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_motion" "$HERE/test_motion.c" "$SRC/common/wsm_motion.c" -lm
run "$TMP/test_motion"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_sim" "$HERE/test_sim.c" "$SRC/common/wsm_sim.c" "$SRC/common/wsm_motion.c" "$SRC/common/wsm_json.c" -lm
run "$TMP/test_sim"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_place" "$HERE/test_place.c"
run "$TMP/test_place"

# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_canvas" "$HERE/test_canvas.c"
run "$TMP/test_canvas"

LINK="$SRC/link_router/wsm_link.c $SRC/link_router/wsm_link_open.c"
# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/test_link" "$HERE/test_link.c" $COMMON "$SRC/link_router/wsm_link.c"
run "$TMP/test_link" "$ROOT/tests/fixtures/link_router" "$SRC/link_router/link-rules.example.json" "$TMP"

step "wsm dev Mac helper (node:test)"
# Needs Node.js 22+ (the helper's own floor); skipped otherwise, like the optional checks below.
if command -v node >/dev/null 2>&1 && node -e 'process.exit(+process.versions.node.split(".")[0] >= 22 ? 0 : 1)'; then
    run node --test "$ROOT"/tests/dev/*.test.mjs
else
    echo "skipped: no Node.js 22+"
fi

step "bridge (line channel) and link routing"
# shellcheck disable=SC2086
run $CC $CFLAGS -o "$TMP/bridge-plain" "$HERE/bridge_main.c" "$SRC/wsm_bridge.c" $COMMON
run sh "$HERE/test-bridge.sh" "$TMP/bridge-plain" "$TMP"
# shellcheck disable=SC2086
run $CC $CFLAGS -DWSM_TEST_WITH_LINK -DWSM_TEST_HOOKS -o "$TMP/bridge" "$HERE/bridge_main.c" "$SRC/wsm_bridge.c" $COMMON $LINK
run sh "$HERE/test-bridge.sh" "$TMP/bridge" "$TMP"
run sh "$HERE/test-link.sh" "$TMP/bridge" "$TMP"

for t in "$HERE"/test-*.sh; do
    case "$t" in */test-bridge.sh|*/test-link.sh) continue ;; esac
    step "$(basename "$t")"
    run sh "$t" "$ROOT" "$TMP"
done

step "host tools (FAT image, OpenCore csr-active-config, provisioning payload)"
run python3 -I "$HERE/test_fat_csr.py" "$ROOT" "$TMP"
run python3 -I "$HERE/test_provision_image.py" "$ROOT" "$TMP"
run python3 -I "$HERE/test_guest_bundle.py" "$ROOT" "$TMP"

if command -v node >/dev/null 2>&1; then
    step "EAS pre-stage caches and .easignore generator (node; EAS_CLI_DIR=<eas-cli> adds the eas-cli equivalence tier)"
    run node "$HERE/eas/test_eas_prestage.cjs" "$ROOT" "$TMP"
else
    echo "== node not installed: EAS pre-stage tests skipped"
fi

step "property lists and JSON parse"
run python3 -I "$HERE/check_plists.py" "$ROOT"

step "host window reporter runs the guest pump"
run python3 -I "$HERE/check_reporter.py" "$ROOT" "$TMP"

if command -v shellcheck >/dev/null 2>&1; then
    step "shellcheck"
    run sh "$HERE/shellcheck.sh" "$ROOT"
else
    echo "== shellcheck not installed: skipped"
fi

step "Objective-C syntax (GNUstep headers + shim)"
rc=0
sh "$HERE/check_objc.sh" || rc=$?
case "$rc" in 0|77) ;; *) echo "FAILED: check_objc.sh"; fail=1 ;; esac

[ "$fail" = 0 ] && echo "ALL GUEST TESTS PASSED" || echo "SOME GUEST TESTS FAILED"
exit "$fail"
