#!/bin/sh
# Builds wsm_notify and wsm-guest-agent inside the macOS guest (Command Line Tools: clang) and
# signs them. A stable signature matters: TCC (Full Disk Access for wsm_notify) remembers the code
# requirement, and an ad-hoc signature changes with every build, which silently drops the grant.
#
#   sh build-notify.sh [--out <dir>] [--dry-run]
#
# Signing: grants/wsm-sign-file.sh ("WSM Dev Signing" from grants/wsm-signing.sh, else ad hoc).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/build
DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "usage: $0 [--out <dir>] [--dry-run]" >&2; exit 2 ;;
    esac
done
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }

COMMON="$HERE/common/wsm_b64.c $HERE/common/wsm_json.c $HERE/common/wsm_outbox.c $HERE/common/wsm_hostcmd.c $HERE/common/wsm_apps.c $HERE/common/wsm_clip.c $HERE/common/wsm_ui.c"
NOTIFY="$HERE/notify/wsm_bplist.c $HERE/notify/wsm_notify_core.c $HERE/notify/wsm_notify_tap.c"
LINK=""
for f in "$HERE/link_router/wsm_link.c" "$HERE/link_router/wsm_link_open.c"; do
    [ -f "$f" ] && LINK="$LINK $f"
done
CFLAGS="-O2 -Wall -Wextra -fobjc-arc -I$HERE"
run mkdir -p "$OUT"
# shellcheck disable=SC2086
run clang $CFLAGS "$HERE/notify/wsm_notify.m" $NOTIFY $COMMON -o "$OUT/wsm_notify" \
    -framework Foundation -framework AppKit -lsqlite3
# shellcheck disable=SC2086
run clang $CFLAGS "$HERE/wsm_guest_agent.m" "$HERE/wsm_bridge.c" $COMMON $LINK -o "$OUT/wsm-guest-agent" \
    -framework Foundation -framework AppKit -framework CoreGraphics -framework CoreServices

sign() {   # <file> <identifier>
    if [ "$DRY" = 1 ]; then sh "$HERE/grants/wsm-sign-file.sh" "$1" "$2" --dry-run; else sh "$HERE/grants/wsm-sign-file.sh" "$1" "$2"; fi
}
sign "$OUT/wsm_notify" com.wsm.notify
sign "$OUT/wsm-guest-agent" com.wsm.guestagent
echo "built: $OUT/wsm_notify $OUT/wsm-guest-agent"
