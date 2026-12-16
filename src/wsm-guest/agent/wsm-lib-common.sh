#!/bin/sh
# Shared by the app library helpers (wsm-lib-*.sh, docs/app-library.md). Sourced, never run.
# POSIX sh: runs as /bin/sh on macOS and under dash in the Linux tests (tests/guest/test-app-library.sh).

PLUTIL=${WSM_PLUTIL:-plutil}

# JSON string (quotes included) for any text: backslash, quote and control characters escaped.
json_str() {
    _t=$(printf '\t'); _r=$(printf '\r')
    printf '"%s"' "$(printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e "s/$_t/\\\\t/g" -e "s/$_r/\\\\r/g" |
        awk 'NR > 1 { printf "\\n" } { printf "%s", $0 }')"
}

# Value of a top-level Info.plist key, or nothing.
plist_get() { "$PLUTIL" -extract "$2" raw -o - "$1" 2>/dev/null; }

# Compares two versions like Sparkle and Homebrew do: numeric runs as numbers, the rest as text.
# Prints -1, 0 or 1.
vercmp() {
    awk -v a="$1" -v b="$2" 'function parts(s, out,   n, t, c) {
            n = 0; t = ""
            for (i = 1; i <= length(s); i++) {
                c = substr(s, i, 1)
                if (c ~ /[0-9]/) { if (t != "" && t !~ /^[0-9]+$/) { out[++n] = t; t = "" } t = t c }
                else if (c ~ /[A-Za-z]/) { if (t != "" && t ~ /^[0-9]+$/) { out[++n] = t; t = "" } t = t c }
                else { if (t != "") out[++n] = t; t = "" }
            }
            if (t != "") out[++n] = t
            return n
        }
        BEGIN {
            na = parts(a, A); nb = parts(b, B); n = na > nb ? na : nb
            for (k = 1; k <= n; k++) {
                x = (k <= na) ? A[k] : "0"; y = (k <= nb) ? B[k] : "0"
                if (x ~ /^[0-9]+$/ && y ~ /^[0-9]+$/) { if (x + 0 < y + 0) { print -1; exit } if (x + 0 > y + 0) { print 1; exit } }
                else if (x ~ /^[0-9]+$/) { print 1; exit }      # 1.0 > 1.0b1
                else if (y ~ /^[0-9]+$/) { print -1; exit }
                else { if (x < y) { print -1; exit } if (x > y) { print 1; exit } }
            }
            print 0
        }'
}
newer() { [ "$(vercmp "$1" "$2")" = 1 ]; }

sha256_of() {
    if command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
    else sha256sum "$1" | cut -d' ' -f1; fi
}

# The Team ID an app is signed with ("" for ad hoc or unsigned).
team_of() { codesign -dv --verbose=2 "$1" 2>&1 | sed -n 's/^TeamIdentifier=//p' | sed 's/^not set$//'; }

# Runs a command as the user when the target is writable, else with passwordless sudo.
as_owner() {   # <path that must be writable> <command...>
    p=$1; shift
    if [ -w "$p" ]; then "$@"; else sudo -n "$@"; fi
}

# Asks an app to quit, then makes sure it did. Returns 0 if it was running.
quit_app() {   # <bundle id> <app path>
    was=1
    pgrep -f "$2/Contents/MacOS/" >/dev/null 2>&1 && was=0
    [ "$was" = 0 ] || return 1
    osascript -e "tell application id \"$1\" to quit" >/dev/null 2>&1
    n=0
    while pgrep -f "$2/Contents/MacOS/" >/dev/null 2>&1 && [ "$n" -lt 20 ]; do sleep 0.5; n=$((n + 1)); done
    pkill -f "$2/Contents/MacOS/" >/dev/null 2>&1
    return 0
}

# Finds the first .app (not a link, at most two folders down) in a folder; with an id, only that bundle.
find_app() {   # <dir> [bundle id]
    for a in "$1"/*.app "$1"/*/*.app; do
        [ -d "$a" ] || continue
        [ -L "$a" ] && continue
        [ -L "$(dirname "$a")" ] && continue
        if [ -n "${2:-}" ] && [ "$(plist_get "$a/Contents/Info.plist" CFBundleIdentifier)" != "$2" ]; then continue; fi
        printf '%s\n' "$a"; return 0
    done
    return 1
}

# A disk image, read-only, without Finder windows. License agreements are accepted. Prints the mount point.
dmg_attach() {   # <dmg> <mount point>
    mkdir -p "$2" || return 1
    yes | hdiutil attach -nobrowse -readonly -noautoopen -noverify -mountpoint "$2" "$1" >/dev/null 2>&1 || { rmdir "$2" 2>/dev/null; return 1; }
    printf '%s\n' "$2"
}
dmg_detach() { hdiutil detach "$1" -quiet >/dev/null 2>&1 || hdiutil detach "$1" -force -quiet >/dev/null 2>&1; rmdir "$1" 2>/dev/null; return 0; }
