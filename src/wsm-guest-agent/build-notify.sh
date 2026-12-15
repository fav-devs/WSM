#!/bin/sh
# Builds wsm_notify and wsm-guest-agent inside the macOS guest (Command Line Tools: clang) and
# signs them. A stable signature matters: TCC (Full Disk Access for wsm_notify) remembers the code
# requirement, and an ad-hoc signature changes with every build, which silently drops the grant.
#
#   sh build-notify.sh [--out <dir>] [--dry-run]
#
# Signing identity, in this order: $WSM_SIGN_IDENTITY (SHA-1 of a code-signing certificate, with
# $WSM_SIGN_KEYCHAIN), else "WSM Dev Signing" in ~/Library/Keychains/wsmsign.keychain-db (made by
# grants/wsm-signing.sh), else ad hoc (with a warning).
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

COMMON="$HERE/common/wsm_b64.c $HERE/common/wsm_json.c $HERE/common/wsm_outbox.c $HERE/common/wsm_hostcmd.c"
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

ident=${WSM_SIGN_IDENTITY:-}
kc=${WSM_SIGN_KEYCHAIN:-$HOME/Library/Keychains/wsmsign.keychain-db}
if [ -z "$ident" ] && [ -f "$kc" ]; then
    ident=$(security find-identity -v -p codesigning "$kc" 2>/dev/null | awk '/"WSM Dev Signing"/ {print $2; exit}')
fi
sign() {   # <file> <identifier>
    if [ -n "$ident" ]; then
        run codesign --force --timestamp=none --options runtime -s "$ident" --keychain "$kc" -i "$2" "$1"
    else
        echo "warning: no WSM Dev Signing identity; signing $1 ad hoc (TCC grants will not survive a rebuild)" >&2
        run codesign --force -s - -i "$2" "$1"
    fi
}
sign "$OUT/wsm_notify" com.wsm.notify
sign "$OUT/wsm-guest-agent" com.wsm.guestagent
echo "built: $OUT/wsm_notify $OUT/wsm-guest-agent"
