#!/bin/sh
# Visual effects (Liquid Glass and transparency) in the macOS guest and its iOS Simulator devices: the user's
# setting (the Manager's "Visual effects" toggle, `wsm glass`). Runs as the user, no sudo. Run through `wsmg glass`.
#
#   wsmg glass status [--json]           the setting, macOS's reduceTransparency, the simulator devices
#   wsmg glass on|full [--json]          Liquid Glass and transparency (the default)
#   wsmg glass off|reduced [--json]      Reduce Transparency on, in macOS and in every simulator device
#
# The setting is ~/Library/Application Support/WSM/transparency, one line: "full" or "reduced" (absent or anything
# else is full). wsm-trim.sh (macOS, at each connect) and wsm-sim-tune.sh (booted simulator devices) follow it too.
# on/off write the setting, then
#   - macOS: defaults write com.apple.universalaccess reduceTransparency -bool <reduced?> (best effort: macOS may
#     protect that domain; the result is reported),
#   - every simulator device that has booted once (data/Library/Preferences exists): booted ones through
#     `xcrun simctl spawn <udid> defaults write com.apple.Accessibility ...`, shut-down ones in that plist on disk.
#     ReduceTransparencyEnabled and EnhancedBackgroundContrastEnabled are both true when reduced, false when full.
#     Each device records the mode it was given in data/Library/Preferences/.wsm-transparency.
# Apps pick the change up when they are reopened (macOS: or log out and in); simulator apps when relaunched.
# The last line of stdout is always one JSON object:
#   {"setting":"full","macos":"full","simulators":3,"simulators_reduced":0}
# macos: reduceTransparency read back (1 reduced, 0 full, unreadable unknown). simulators: devices with a data
# folder; simulators_reduced: those whose .wsm-transparency says reduced (or, with no such marker, the old
# .wsm-tuned marker: the old sim-tune forced reduced).
# Exit codes: 0 ok, 1 the setting could not be saved, 2 usage.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
if [ -n "${WSM_GLASS_TEST_PATH:-}" ]; then PATH="$WSM_GLASS_TEST_PATH:$PATH"; fi
SUPPORT=${WSM_SUPPORT_DIR:-$HOME/Library/Application Support/WSM}
SETTING_FILE=$SUPPORT/transparency
DEVICES=${WSM_SIM_DEVICES:-$HOME/Library/Developer/CoreSimulator/Devices}
USAGE="usage: wsmg glass [status [--json]|on|off|full|reduced [--json]]"

MODE="" JSON=0
for a in "$@"; do
    case "$a" in
        status|--status) m=status ;;
        on|full|--on) m=full ;;
        off|reduced|--off) m=reduced ;;
        --json) JSON=1; continue ;;
        -h|--help|help) echo "$USAGE"; exit 0 ;;
        *) echo "wsm-glass: unknown argument $a ($USAGE)" >&2; exit 2 ;;
    esac
    [ -z "$MODE" ] || { echo "wsm-glass: one of status, on, off ($USAGE)" >&2; exit 2; }
    MODE=$m
done
[ -n "$MODE" ] || MODE=status

say() { [ "$JSON" = 1 ] || printf '%s\n' "$*"; }
first_word() { sed -n '1{s/[[:space:]]//g;p;}' "$1" 2>/dev/null; }
setting() {   # the stored setting: reduced, or full (absent or anything else)
    case "$(first_word "$SETTING_FILE")" in reduced) echo reduced ;; *) echo full ;; esac
}
macos() {   # reduceTransparency as macOS has it: reduced, full or unknown
    case "$(defaults read com.apple.universalaccess reduceTransparency 2>/dev/null)" in
        1) echo reduced ;;
        0) echo full ;;
        *) echo unknown ;;
    esac
}
device_mode() {   # <device folder>: the mode it was last given (reduced or full)
    p="$1/data/Library/Preferences"
    if [ -f "$p/.wsm-transparency" ]; then
        case "$(first_word "$p/.wsm-transparency")" in reduced) echo reduced ;; *) echo full ;; esac
    elif [ -f "$p/.wsm-tuned" ]; then
        echo reduced
    else
        echo full
    fi
}
json() {
    n=0 r=0
    for d in "$DEVICES"/*/; do
        [ -d "${d}data" ] || continue
        n=$((n + 1))
        [ "$(device_mode "${d%/}")" = reduced ] && r=$((r + 1))
    done
    printf '{"setting":"%s","macos":"%s","simulators":%d,"simulators_reduced":%d}\n' "$(setting)" "$(macos)" "$n" "$r"
}
booted_udids() {   # the booted simulator devices; nothing without Xcode (xcrun alone would offer to install it)
    xcode-select -p >/dev/null 2>&1 || return 0
    xcrun simctl list devices booted 2>/dev/null | sed -nE 's/.*\(([0-9A-F-]{36})\) \(Booted\).*/\1/p'
}

if [ "$MODE" = status ]; then
    if [ "$JSON" = 0 ]; then
        j=$(json)
        s=$(setting) mac=$(macos)
        echo "Visual effects (Liquid Glass and transparency): $s"
        case "$mac" in
            unknown) echo "macOS: unknown (com.apple.universalaccess reduceTransparency could not be read)" ;;
            reduced) echo "macOS: reduced (Reduce transparency on)" ;;
            *) echo "macOS: full (Reduce transparency off)" ;;
        esac
        n=$(printf '%s\n' "$j" | sed -n 's/.*"simulators":\([0-9]*\),.*/\1/p')
        r=$(printf '%s\n' "$j" | sed -n 's/.*"simulators_reduced":\([0-9]*\)}.*/\1/p')
        echo "iOS Simulator devices: $n ($r with reduced transparency)"
        printf '%s\n' "$j"
    else
        json
    fi
    exit 0
fi

# on / off
want=$MODE
flag=false
[ "$want" = reduced ] && flag=true
tmp="$SETTING_FILE.tmp.$$"
if mkdir -p "$SUPPORT" 2>/dev/null && { printf '%s\n' "$want" > "$tmp"; } 2>/dev/null && mv -f "$tmp" "$SETTING_FILE"; then
    say "glass: setting $want (saved in $SETTING_FILE)"
else
    rm -f "$tmp" 2>/dev/null
    echo "wsm-glass: could not save the setting in $SETTING_FILE" >&2
    json
    exit 1
fi

if defaults write com.apple.universalaccess reduceTransparency -bool "$flag" >/dev/null 2>&1; then
    say "glass: macOS reduceTransparency $flag"
else
    say "glass: macOS refused to change com.apple.universalaccess reduceTransparency (it protects that domain): set it in System Settings > Accessibility > Display > Reduce transparency"
fi

booted=" $(booted_udids | tr '\n' ' ') "
changed=0 failed=0
for d in "$DEVICES"/*/; do
    d=${d%/}
    p="$d/data/Library/Preferences"
    [ -d "$p" ] || continue   # never booted: wsm-sim-tune.sh applies the setting at its first boot
    udid=$(basename "$d")
    case "$booted" in
        *" $udid "*)
            how=booted
            xcrun simctl spawn "$udid" defaults write com.apple.Accessibility ReduceTransparencyEnabled -bool "$flag" >/dev/null 2>&1 &&
                xcrun simctl spawn "$udid" defaults write com.apple.Accessibility EnhancedBackgroundContrastEnabled -bool "$flag" >/dev/null 2>&1
            ok=$? ;;
        *)
            how="shut down"
            defaults write "$p/com.apple.Accessibility" ReduceTransparencyEnabled -bool "$flag" >/dev/null 2>&1 &&
                defaults write "$p/com.apple.Accessibility" EnhancedBackgroundContrastEnabled -bool "$flag" >/dev/null 2>&1
            ok=$? ;;
    esac
    if [ "$ok" = 0 ] && { printf '%s\n' "$want" > "$p/.wsm-transparency"; } 2>/dev/null; then
        changed=$((changed + 1))
        say "glass: simulator $udid ($how): $want"
    else
        failed=$((failed + 1))
        say "glass: simulator $udid ($how): could not be changed"
    fi
done
say "glass: $changed simulator device(s) set to $want$([ "$failed" = 0 ] || echo ", $failed failed")"
say "macOS apps pick it up when they are reopened (or log out and in); simulator apps when relaunched."
json
exit 0
