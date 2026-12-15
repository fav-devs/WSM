#!/bin/sh
# Builds every compiled guest helper inside the macOS guest (Command Line Tools: clang, no Xcode) and
# signs each with the stable "WSM Dev Signing" identity (grants/wsm-sign-file.sh, else ad hoc).
# `wsmg build` and `wsmg install` call this; it can also be run by hand.
#
#   sh build-all.sh [--out <dir>] [--only <name,...>] [--dry-run]
#
# Outputs (in --out, default ./build): wsm-guest-agent, wsm_notify, wsm_winshot, wsm_apps, wsm_dropper,
# wsm_session, wsm-memd, wsm-watchdog, "WSM Link Router.app", "WSM Companion.app".
# One helper that does not build (an older SDK without ScreenCaptureKit, say) does not stop the others:
# the failures are listed at the end and the exit code is 1. wsm-guest-agent is the one that matters
# most (the host's window reporter runs `wsm-guest-agent pump`).
#
# The source paths must not contain spaces (the clang command lines are word lists): wsmg copies the
# sources to a temporary directory first, because ~/Library/Application Support has one.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/build
DRY=0 ONLY=""
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT=$2; shift 2 ;;
        --only) ONLY=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "usage: $0 [--out <dir>] [--only <name,...>] [--dry-run]" >&2; exit 2 ;;
    esac
done
case "$HERE" in *" "*) echo "build-all.sh: the source path must not contain spaces: $HERE" >&2; exit 2 ;; esac
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
want() { [ -z "$ONLY" ] && return 0; case ",$ONLY," in *",$1,"*) return 0 ;; esac; return 1; }
sign() {   # <file> <identifier>
    if [ "$DRY" = 1 ]; then sh "$HERE/grants/wsm-sign-file.sh" "$1" "$2" --dry-run
    else sh "$HERE/grants/wsm-sign-file.sh" "$1" "$2"; fi
}
failed=""
fail() { echo "build-all: $1 FAILED" >&2; failed="$failed $1"; }

CFLAGS="-O2 -Wall -Wextra -fobjc-arc -mmacosx-version-min=12.0 -I$HERE"
COMMON="$HERE/common/wsm_b64.c $HERE/common/wsm_json.c $HERE/common/wsm_outbox.c $HERE/common/wsm_hostcmd.c $HERE/common/wsm_apps.c $HERE/common/wsm_clip.c $HERE/common/wsm_ui.c"
run mkdir -p "$OUT"

# wsm-guest-agent and wsm_notify: the existing script, unchanged.
if want wsm-guest-agent || want wsm_notify; then
    if [ "$DRY" = 1 ]; then sh "$HERE/build-notify.sh" --out "$OUT" --dry-run || fail "wsm-guest-agent/wsm_notify"
    else sh "$HERE/build-notify.sh" --out "$OUT" || fail "wsm-guest-agent/wsm_notify"; fi
fi

# shellcheck disable=SC2086  # CFLAGS and the source lists are word lists on purpose
if want wsm_winshot; then
    if run clang $CFLAGS "$HERE/wsm_winshot.m" -o "$OUT/wsm_winshot" \
        -framework Foundation -framework AppKit -framework CoreGraphics -framework ImageIO \
        -framework UniformTypeIdentifiers -framework ScreenCaptureKit -framework ApplicationServices \
        -framework CoreMedia -framework CoreVideo -lcompression; then sign "$OUT/wsm_winshot" com.wsm.winshot
    else fail wsm_winshot; fi
fi
# shellcheck disable=SC2086
if want wsm_apps; then
    if run clang $CFLAGS "$HERE/wsm_apps.m" $COMMON -o "$OUT/wsm_apps" \
        -framework Foundation -framework AppKit -framework CoreGraphics -framework ApplicationServices; then
        sign "$OUT/wsm_apps" com.wsm.apps
    else fail wsm_apps; fi
fi
# shellcheck disable=SC2086
if want wsm_dropper; then
    if run clang $CFLAGS "$HERE/wsm_dropper.m" -o "$OUT/wsm_dropper" -framework AppKit -framework CoreGraphics; then
        sign "$OUT/wsm_dropper" com.wsm.dropper
    else fail wsm_dropper; fi
fi
# shellcheck disable=SC2086
if want wsm_session; then
    if run clang $CFLAGS "$HERE/wsm_session.m" -o "$OUT/wsm_session" -framework Foundation; then
        sign "$OUT/wsm_session" com.wsm.session
    else fail wsm_session; fi
fi
# wsm-memd (adaptive memory, docs/adaptive-memory.md): plain C, links the user side of libwsmbus.
# The bus contract lives in the repository's wsm-runtime tree (wsmg copies it next to this folder).
PROTO_DIR=$HERE/../wsm-runtime/include/wsm/bus
# shellcheck disable=SC2086
if want wsm-memd; then
    if [ ! -f "$PROTO_DIR/wsm_bus_proto.h" ] && [ "$DRY" = 0 ]; then
        fail "wsm-memd (wsm_bus_proto.h not found in $PROTO_DIR)"
    elif run clang -O2 -Wall -Wextra -mmacosx-version-min=12.0 -I"$HERE/memory" -I"$HERE/bus" -I"$PROTO_DIR" \
        "$HERE/memory/wsm_memd_mac.c" "$HERE/memory/wsm_memd_core.c" "$HERE/memory/wsm_mem_policy.c" \
        "$HERE/bus/wsm_bus_client.c" "$HERE/bus/wsm_bus_ring.c" -o "$OUT/wsm-memd" -framework IOKit -framework CoreFoundation; then
        sign "$OUT/wsm-memd" com.wsm.memd
    else fail wsm-memd; fi
fi
# wsm-winbus (window pictures over the WSM bus, docs/window-bus.md): plain C, libwsmbus + the relay core.
# shellcheck disable=SC2086
if want wsm-winbus; then
    if [ ! -f "$PROTO_DIR/wsm_bus_proto.h" ] && [ "$DRY" = 0 ]; then
        fail "wsm-winbus (wsm_bus_proto.h not found in $PROTO_DIR)"
    elif run clang -O2 -Wall -Wextra -mmacosx-version-min=12.0 -I"$HERE/window" -I"$HERE/bus" -I"$PROTO_DIR" \
        "$HERE/window/wsm_winbus_mac.c" "$HERE/window/wsm_winbus_core.c" \
        "$HERE/bus/wsm_bus_client.c" "$HERE/bus/wsm_bus_ring.c" -o "$OUT/wsm-winbus" -framework IOKit -framework CoreFoundation; then
        sign "$OUT/wsm-winbus" com.wsm.winbus
    else fail wsm-winbus; fi
fi
# wsm-watchdog (docs/guest-watchdog.md): plain C, no frameworks.
# shellcheck disable=SC2086
if want wsm-watchdog; then
    if run clang -O2 -Wall -Wextra -mmacosx-version-min=12.0 "$HERE/watchdog/wsm_watchdog_main.c" \
        "$HERE/watchdog/wsm_watchdog_engine.c" "$HERE/watchdog/wsm_watchdog_core.c" \
        "$HERE/common/wsm_json.c" "$HERE/common/wsm_b64.c" "$HERE/common/wsm_outbox.c" -o "$OUT/wsm-watchdog"; then
        sign "$OUT/wsm-watchdog" com.wsm.watchdog
    else fail wsm-watchdog; fi
fi
if want linkrouter; then
    if [ "$DRY" = 1 ]; then sh "$HERE/link_router/build-link-router.sh" --out "$OUT" --dry-run || fail linkrouter
    else sh "$HERE/link_router/build-link-router.sh" --out "$OUT" || fail linkrouter; fi
fi
if want companion; then
    if [ "$DRY" = 1 ]; then sh "$HERE/companion/build-companion.sh" --out "$OUT" --dry-run || fail companion
    else sh "$HERE/companion/build-companion.sh" --out "$OUT" || fail companion; fi
fi

if [ -n "$failed" ]; then echo "build-all: not built:$failed" >&2; exit 1; fi
echo "build-all: ok ($OUT)"
