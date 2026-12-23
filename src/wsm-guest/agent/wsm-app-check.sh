#!/bin/zsh
# Runs inside the macOS runtime when an app was opened but no window came (#155). Says why, as
# one line WSM shows the user:
#
#   wsm-app-check.sh </Applications/Some.app>
#   -> CHECK <reason> <detail...>
#
# Reasons: running (it runs, maybe a menu bar app or a window still loading), crashed, arm64
# (Apple silicon only), needs-macos (newer macOS than the runtime's), damaged, missing, unknown.
setopt NULL_GLOB
app="$1"
[[ -d "$app" ]] || { echo "CHECK missing $app"; exit 0; }
plist="$app/Contents/Info.plist"
exe_name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null)
exe="$app/Contents/MacOS/$exe_name"
[[ -n "$exe_name" && -f "$exe" ]] || { echo "CHECK damaged no executable in the app"; exit 0; }

if pgrep -f "$app/Contents/MacOS/" >/dev/null 2>&1; then
    agent=$(/usr/libexec/PlistBuddy -c 'Print :LSUIElement' "$plist" 2>/dev/null)
    [[ "$agent" == "true" || "$agent" == "1" ]] && { echo "CHECK running menu-bar"; exit 0; }
    echo "CHECK running window"; exit 0
fi

# file, not lipo: macOS 27 has only Xcode's stub of lipo, which opens an install dialog. 27 runs
# Apple silicon code through its translator, Finder's included; only 26 can't.
archs=$(file -b "$exe" 2>/dev/null | grep -oE 'x86_64|arm64e?' | sort -u | tr '\n' ' ')
major=${$(sw_vers -productVersion)%%.*}
if (( major < 27 )) && [[ -n "$archs" && "$archs" != *x86_64* ]]; then echo "CHECK arm64 $archs"; exit 0; fi

need=$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$plist" 2>/dev/null)
have=$(sw_vers -productVersion)
if [[ -n "$need" ]]; then
    newer=$(printf '%s\n%s\n' "$need" "$have" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)
    if [[ "$newer" == "$need" && "$need" != "$have" ]]; then echo "CHECK needs-macos $need $have"; exit 0; fi
fi

# A crash report written in the last 3 minutes. The newest by a loop over the globs, not ls: with
# NULL_GLOB and no report, ls listed the home folder (a false "crashed"), and $(...) split report
# names with spaces ("Microsoft Word-...ips").
newest= newest_at=0
for r in ~/Library/Logs/DiagnosticReports/"$exe_name"*.ips /Library/Logs/DiagnosticReports/"$exe_name"*.ips; do
    at=$(stat -f %m "$r" 2>/dev/null) || continue
    (( at > newest_at )) && { newest=$r; newest_at=$at; }
done
if [[ -n "$newest" ]] && (( $(date +%s) - newest_at < 180 )); then
    f=$newest
    body=$(mktemp /tmp/wsm-ips.XXXXXX)
    tail -n +2 "$f" > "$body"
    kind=$(plutil -extract exception.type raw -o - "$body" 2>/dev/null)
    why=$(plutil -extract termination.indicator raw -o - "$body" 2>/dev/null)
    lib=$(plutil -extract termination.details.0 raw -o - "$body" 2>/dev/null)
    rm -f "$body"
    echo "CHECK crashed ${kind:-crash} ${why} ${lib}" | tr '\n' ' '; echo; exit 0
fi

if ! codesign --verify "$app" >/dev/null 2>&1; then echo "CHECK damaged signature"; exit 0; fi
echo "CHECK unknown"
