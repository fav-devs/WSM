#!/bin/sh
# wsmg timezone ZONE: macOS gets Windows' time zone (#229). Setup leaves it on US Pacific time, and macOS's own "set
# automatically" finds no location in a virtual Mac. Once per zone: a zone the user picks in macOS stays until Windows'
# own zone changes (the last zone WSM set is kept in ~/Library/WSM/timezone). The host (window_streamer.cpp) runs it at
# every connect with the IANA name of Windows' zone (host_timezone.hpp). systemsetup refuses some names Windows gives
# (Asia/Saigon, America/Buenos_Aires, Etc/UTC) though macOS has their files: those are linked the way macOS does it.
# Exit 0 set (or already set), 1 not set, 2 usage.
z=${1:-}
case "$z" in
    ''|/*|*/|-*|*[!A-Za-z0-9/_+-]*) echo "usage: wsmg timezone ZONE (an IANA name such as Europe/Berlin)" >&2; exit 2 ;;
esac
[ ${#z} -le 64 ] || exit 2
m="$HOME/Library/WSM/timezone"
[ "$(cat "$m" 2>/dev/null)" = "$z" ] && exit 0
[ -f "/usr/share/zoneinfo/$z" ] || { echo "timezone: macOS has no zone $z" >&2; exit 1; }
sudo -n defaults write /Library/Preferences/com.apple.timezone.auto Active -bool false 2>/dev/null
sudo -n systemsetup -settimezone "$z" >/dev/null 2>&1
case $(readlink /etc/localtime) in
    */zoneinfo/"$z") ;;
    *) sudo -n ln -sfh "/var/db/timezone/zoneinfo/$z" /etc/localtime && notifyutil -p com.apple.system.timezone ;;
esac
case $(readlink /etc/localtime) in
    */zoneinfo/"$z") mkdir -p "$HOME/Library/WSM" && echo "$z" > "$m"; echo "timezone: $z" ;;
    *) echo "timezone: macOS kept $(readlink /etc/localtime)" >&2; exit 1 ;;
esac
