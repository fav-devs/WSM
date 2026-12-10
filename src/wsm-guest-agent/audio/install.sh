#!/bin/sh
# Install or remove the "WSM Audio" HAL plug-in IN THE macOS GUEST (a disposable dev VM first: docs/virtual-devices.md,
# "First-run test plan"). Needs admin (sudo). Restarting coreaudiod interrupts all sound on that Mac for a second.
#   sudo sh install.sh WSMAudio.driver.tgz     install (or update)
#   sudo sh install.sh --remove                remove
#   sh install.sh --dry-run ...                print what would run
set -eu
DEST=/Library/Audio/Plug-Ins/HAL
DRY=0
[ "${1:-}" = --dry-run ] && { DRY=1; shift; }
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
restart_audio() {
    # coreaudiod rescans the HAL plug-in folder only when it starts.
    run launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null || run killall coreaudiod
}
[ $# -ge 1 ] || { echo "usage: $0 [--dry-run] <WSMAudio.driver.tgz | WSMAudio.driver | --remove>" >&2; exit 2; }
if [ "$DRY" = 0 ] && [ "$(id -u)" != 0 ]; then echo "run with sudo" >&2; exit 1; fi

if [ "$1" = --remove ]; then
    run rm -rf "$DEST/WSMAudio.driver"
    restart_audio
    echo "WSM Audio removed"
    exit 0
fi

SRC=$1
TMP=""
case "$SRC" in
*.tgz | *.tar.gz)
    TMP=$(mktemp -d /tmp/wsmaudio.XXXXXX)
    run tar -xzf "$SRC" -C "$TMP"
    SRC="$TMP/WSMAudio.driver" ;;
esac
if [ "$DRY" = 0 ]; then
    [ -f "$SRC/Contents/MacOS/WSMAudio" ] || { echo "not a WSMAudio.driver bundle: $SRC" >&2; exit 1; }
    codesign --verify "$SRC" || { echo "bad signature on $SRC" >&2; exit 1; }
fi
run mkdir -p "$DEST"
run rm -rf "$DEST/WSMAudio.driver"
run cp -R "$SRC" "$DEST/"
run chown -R root:wheel "$DEST/WSMAudio.driver"
run chmod -R go-w "$DEST/WSMAudio.driver"
[ -n "$TMP" ] && run rm -rf "$TMP"
restart_audio
echo "WSM Audio installed: 'WSM Speakers' and 'WSM Microphone' should appear in Sound settings."
echo "Logs: log stream --predicate 'subsystem == \"com.wsm.audio\"'"
