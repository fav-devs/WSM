#!/bin/zsh
# wsm-desktop.sh on|off|sync on|sync off|status
#
# Guest side of WSM's "Mac Desktop mode" (the whole macOS screen in one Windows window).
# Rootless mode (wsm-trim.sh) hides the Dock for good so it never shows up inside an app window.
# Desktop mode wants the Dock like on any Mac. A marker file records that Desktop mode is on, and
# wsm-trim.sh honours it, so a reconnect while the mode is on does not hide the Dock again.
#
#   on        marker + Dock visible (Dock restarts only when its settings actually change)
#   off       no marker + the rootless Dock settings back (same rule)
#   sync X    what the daemon does on every (re)connect, before wsm-trim.sh: make the guest match the
#             daemon's state even after a daemon crash. "sync on" = "on", "sync off" = "off".
#   status    prints "on" or "off"
# Idempotent: running it twice changes nothing the second time. Nothing here touches the menu bar
# (wsm-trim.sh does not hide it), Finder or running apps.
MARKER="$HOME/Library/Application Support/WSM/desktop-mode"

dock_hidden() { [[ "$(defaults read com.apple.dock autohide 2>/dev/null)" == 1 && "$(defaults read com.apple.dock autohide-delay 2>/dev/null)" == 86400 ]]; }

dock_visible() {
    if dock_hidden || [[ "$(defaults read com.apple.dock autohide 2>/dev/null)" == 1 ]]; then
        defaults write com.apple.dock autohide -bool false
        defaults delete com.apple.dock autohide-delay 2>/dev/null
        defaults delete com.apple.dock autohide-time-modifier 2>/dev/null
        killall Dock 2>/dev/null
    fi
}

dock_rootless() {
    if ! dock_hidden; then
        defaults write com.apple.dock autohide -bool true
        defaults write com.apple.dock autohide-delay -float 86400
        defaults write com.apple.dock autohide-time-modifier -float 0
        defaults write com.apple.dock no-bouncing -bool true
        killall Dock 2>/dev/null
    fi
}

mode=$1
[[ $mode == sync ]] && mode=$2
case $mode in
    on)     mkdir -p "${MARKER:h}"; touch "$MARKER"; dock_visible; echo on ;;
    off)    rm -f "$MARKER"; dock_rootless; echo off ;;
    status) [[ -e "$MARKER" ]] && echo on || echo off ;;
    *)      echo "usage: wsm-desktop.sh on|off|sync on|sync off|status" >&2; exit 2 ;;
esac
