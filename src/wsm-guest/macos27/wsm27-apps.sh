#!/bin/bash
# Brings the apps of the macOS 26 that macOS 27 was built from into 27, run as root inside 27.
# 27 starts with an empty Applications folder, so WSM's library listed apps that weren't there any
# more. Copies what 27 doesn't have: the apps, and those apps' own settings. Never replaces anything
# in 27 and never writes to 26's volume (mounted read-only). Not brought: the keychain (sign in to
# the apps again), background services installed by packages, documents.
# Can be run again: a finished app is skipped, a half copied one was never in /Applications.
# Base system tools only (no python3, lipo: on 27 they are Xcode stubs that open a dialog).
#
#   sudo bash wsm27-apps.sh start <most GB to copy>   runs in the background
#   sudo bash wsm27-apps.sh status                    "WSM27-APPS:" RUNNING / DONE / FAIL line
set -u
ROOT=${WSM27_ROOT:-}                       # overrides: tests only
S=${WSM27_STATE:-$ROOT/Library/WSM/apps-from-26}
OLD=${WSM27_OLD:-/private/var/tmp/wsm27-old26}
PB=${WSM27_PB:-/usr/libexec/PlistBuddy}
U=wsm
say() { echo "WSM27-APPS: $*"; }
[ "$(id -u)" = 0 ] || [ -n "$ROOT" ] || { say "FAIL needs root"; exit 1; }

info() { diskutil info "$1" 2>/dev/null | awk -F': *' -v k="$2" '$1 ~ "^ *"k"$" {print $2; exit}'; }

# 26's Data volume: the Data role of the one volume group that has a System volume and isn't the
# booted one (the same rule as wsm27-remove-26.sh). Never by name or number.
old_data() {
    local booted container plist i=0 dev role grp rows groups
    booted=$(info / "APFS Volume Group"); container=$(info / "APFS Container")
    [ -n "$booted" ] && [ -n "$container" ] || return 1
    plist=$(mktemp); rows=
    diskutil apfs list -plist "$container" > "$plist" 2>/dev/null || { rm -f "$plist"; return 1; }
    while dev=$($PB -c "Print :Containers:0:Volumes:$i:DeviceIdentifier" "$plist" 2>/dev/null); do
        role=$($PB -c "Print :Containers:0:Volumes:$i:Roles:0" "$plist" 2>/dev/null)
        grp=$($PB -c "Print :Containers:0:Volumes:$i:VolumeGroupUUID" "$plist" 2>/dev/null)
        [ -z "$grp" ] && grp=$(info "$dev" "APFS Volume Group")
        rows="$rows${role:-none}|${grp:--}|$dev
"
        i=$((i + 1))
    done
    rm -f "$plist"
    groups=$(printf '%s' "$rows" | awk -F'|' -v b="$booted" '$1=="System" && $2!=b && $2!="-" {print $2}' | sort -u)
    [ -n "$groups" ] && [ "$(echo "$groups" | wc -l | tr -d ' ')" = 1 ] || return 1
    printf '%s' "$rows" | awk -F'|' -v g="$groups" '$1=="Data" && $2==g {print $3; exit}'
}

unmount_old() { [ -n "${WSM27_OLD:-}" ] || umount "$OLD" 2>/dev/null || diskutil unmount force "$OLD" >/dev/null 2>&1; }
mount_old() {
    [ -n "${WSM27_OLD:-}" ] && return 0
    local dev; dev=$(old_data); [ -n "$dev" ] || { echo "macOS 26's disk wasn't found"; return 1; }
    unmount_old
    mkdir -p "$OLD"; chmod 700 "$OLD"
    mount_apfs -o rdonly,nobrowse "/dev/$dev" "$OLD" 2>/dev/null ||
        diskutil mount readOnly -mountPoint "$OLD" "$dev" >/dev/null 2>&1
    [ -d "$OLD/Applications" ] || { echo "macOS 26's disk couldn't be opened"; return 1; }
}

left_kb() { df -k "$ROOT/Applications" | awk 'NR==2 {print $4}'; }
size_kb() { du -sk "$1" 2>/dev/null | awk '{print $1}'; }

# copy <from> <to>: whole or not at all, and only when there is room: 10 GB stay free in macOS, and
# the host's limit (its drive grows with what is copied here).
copy() {
    local kb tmp; kb=$(size_kb "$1"); kb=${kb:-0}
    if [ "$kb" -gt "$BUDGET" ] || [ $(($(left_kb) - kb)) -lt 10485760 ]; then return 2; fi
    tmp="$(dirname "$2")/.wsm27-copying"
    rm -rf "$tmp"
    if ditto "$1" "$tmp" && mv "$tmp" "$2"; then BUDGET=$((BUDGET - kb)); return 0; fi
    rm -rf "$tmp"; return 1
}

# The names an app uses for its settings folders: its id, its names, its maker ("Google" for
# com.google.Chrome; the disk ignores case).
app_names() {
    local p="$1/Contents/Info.plist" id maker
    id=$($PB -c 'Print :CFBundleIdentifier' "$p" 2>/dev/null)
    maker=$(echo "$id" | awk -F. 'NF>=3 {print $2}')
    { echo "$id"; $PB -c 'Print :CFBundleName' "$p" 2>/dev/null; $PB -c 'Print :CFBundleDisplayName' "$p" 2>/dev/null
      basename "$1" .app; case "$maker" in ''|apple|electron|github) ;; *) echo "$maker";; esac; } |
        grep -v -e '^$' -e '/' -e '^\.' | grep -vix apple | sort -u
}

bring_settings() {          # the settings of one app, where 27 has none of that name
    local app=$1 n id f b rel
    id=$($PB -c 'Print :CFBundleIdentifier' "$app/Contents/Info.plist" 2>/dev/null)
    while IFS= read -r n; do
        for rel in "Users/$U/Library/Application Support" "Library/Application Support"; do
            [ -d "$OLD/$rel/$n" ] && [ -d "$ROOT/$rel" ] && [ ! -e "$ROOT/$rel/$n" ] &&
                if copy "$OLD/$rel/$n" "$ROOT/$rel/$n"; then
                    case "$rel" in Users/*) chown -R "$U" "$ROOT/$rel/$n" 2>/dev/null;; esac
                else echo "settings not brought: $rel/$n"; fi
        done
    done <<< "$(app_names "$app")"
    [ -n "$id" ] || return 0
    for f in "$OLD/Users/$U/Library/Preferences/$id.plist" "$OLD/Users/$U/Library/Preferences/$id."*.plist; do
        b="$ROOT/Users/$U/Library/Preferences/$(basename "$f")"
        [ -f "$f" ] && [ ! -e "$b" ] && cp -p "$f" "$b" && chown "$U" "$b" 2>/dev/null
    done
    if [ "$id" = com.microsoft.VSCode ] && [ -d "$OLD/Users/$U/.vscode" ] && [ ! -e "$ROOT/Users/$U/.vscode" ]; then
        copy "$OLD/Users/$U/.vscode" "$ROOT/Users/$U/.vscode" || echo "settings not brought: .vscode"
    fi
    return 0
}

run() {
    local why e n a brought=0 room= failed= total=0 at=0
    why=$(mount_old) || { echo "FAIL $why"; return 1; }
    for e in "$OLD"/Applications/*; do [ -d "$e" ] && [ ! -L "$e" ] && total=$((total + 1)); done
    for e in "$OLD"/Applications/*; do
        [ -d "$e" ] && [ ! -L "$e" ] || continue
        at=$((at + 1)); n=$(basename "$e")
        case "$n" in Install\ macOS*|Utilities|Safari.app) continue;; esac
        if [ ! -e "$ROOT/Applications/$n" ]; then
            echo "AT ${n%.app} ($at of $total)"
            copy "$e" "$ROOT/Applications/$n"
            case $? in
                0) brought=$((brought + 1)) ;;
                2) room="$room${room:+, }${n%.app}"; continue ;;
                *) failed="$failed${failed:+, }${n%.app}"; continue ;;
            esac
        fi
        for a in "$ROOT/Applications/$n" "$ROOT/Applications/$n"/*.app; do
            [ -f "$a/Contents/Info.plist" ] || continue
            xattr -dr com.apple.quarantine "$a" 2>/dev/null
            bring_settings "$a"
            # So `open -b <id>` finds it at once.
            [ -n "$ROOT" ] || sudo -u "$U" /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$a" >/dev/null 2>&1
        done
    done
    unmount_old
    echo "DONE $brought|$room|$failed"
}

case "${1:-}" in
start)
    mkdir -p "$S"
    if [ -f "$S/pid" ] && kill -0 "$(cat "$S/pid")" 2>/dev/null; then say "RUNNING"; exit 0; fi
    gb=${2:-0}; case "$gb" in ''|*[!0-9]*) gb=0;; esac
    BUDGET=$((gb * 1048576))
    : > "$S/log"
    ( trap '' HUP; cd /tmp || exit 1; run > "$S/log" 2>&1 ) > /dev/null 2>&1 < /dev/null &
    echo $! > "$S/pid"
    disown 2>/dev/null || true
    say "STARTED"
    ;;
status)
    last=$(grep -E '^(DONE|FAIL) ' "$S/log" 2>/dev/null | tail -1)
    if [ -n "$last" ]; then say "$last"
    elif [ -f "$S/pid" ] && kill -0 "$(cat "$S/pid")" 2>/dev/null; then
        say "RUNNING $(grep '^AT ' "$S/log" 2>/dev/null | tail -1 | cut -c4-)"
    else say "FAIL stopped before it finished (macOS restarted?)"; fi
    ;;
*) sed -n 2,14p "$0"; exit 2 ;;
esac
