#!/bin/sh
# Builds "WSM Companion.app" inside the macOS guest (Command Line Tools: clang, no Xcode) and signs
# it with the stable WSM Dev Signing identity (grants/wsm-sign-file.sh, else ad hoc), identifier
# com.wsm.companion. build-all.sh calls it; it can also be run by hand.
#
#   sh build-companion.sh [--out <dir>] [--dry-run]       default out: companion/build
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/.." && pwd)
OUT=$HERE/build
DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "usage: $0 [--out <dir>] [--dry-run]" >&2; exit 2 ;;
    esac
done
case "$SRC" in *" "*) echo "build-companion.sh: the source path must not contain spaces: $SRC" >&2; exit 2 ;; esac
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }

APP="$OUT/WSM Companion.app"
C_SOURCES="$SRC/common/wsm_b64.c $SRC/common/wsm_json.c $SRC/common/wsm_outbox.c $SRC/common/wsm_hostcmd.c $SRC/common/wsm_apps.c $SRC/common/wsm_clip.c $SRC/common/wsm_ui.c $SRC/common/wsm_motion.c"

# Start from a clean bundle so no stale file is signed into it.
if [ -d "$APP" ]; then run rm -rf "$APP"; fi
run mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
# shellcheck disable=SC2086  # C_SOURCES is a word list on purpose (paths without spaces)
run clang -O2 -Wall -Wextra -fobjc-arc -mmacosx-version-min=12.0 -I"$SRC" \
    "$HERE/WSMCompanion.m" $C_SOURCES -o "$APP/Contents/MacOS/WSMCompanion" \
    -framework Cocoa
run cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
run plutil -lint "$APP/Contents/Info.plist"
if [ "$DRY" = 1 ]; then sh "$SRC/grants/wsm-sign-file.sh" "$APP" com.wsm.companion --dry-run
else sh "$SRC/grants/wsm-sign-file.sh" "$APP" com.wsm.companion; fi
echo "built: $APP"
