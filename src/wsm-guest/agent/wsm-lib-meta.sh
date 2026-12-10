#!/bin/sh
# Bundle metadata of installed apps, and where each one gets its updates (docs/app-library.md).
#
#   wsm-lib-meta.sh <app>...
#
# One JSON line per app:
#   {"path","id","name","version","build","min_macos","feed","team","source"}
# source: "mas:<App Store id>" (an App Store receipt), "cask:<token>" (Homebrew installed it),
#         "sparkle:<feed>" (Info.plist SUFeedURL, https only), or "" (none known: the app is updated by hand).
set -u
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source-path=SCRIPTDIR source=wsm-lib-common.sh
. "$here/wsm-lib-common.sh"

caskroom() {
    if [ -n "${WSM_CASKROOM:-}" ]; then echo "$WSM_CASKROOM"; return; fi
    for d in /usr/local/Caskroom /opt/homebrew/Caskroom; do [ -d "$d" ] && { echo "$d"; return; }; done
}

# Homebrew keeps each installed cask's definition under Caskroom/<token>/.metadata: the token whose definition
# names this app's bundle installed it.
cask_of() {   # <app file name>
    room=$(caskroom)
    [ -n "$room" ] || return 0
    for def in "$room"/*/.metadata/*/*/Casks/*.json "$room"/*/.metadata/*/*/Casks/*.rb; do
        [ -f "$def" ] || continue
        if grep -qF "\"$1\"" "$def" 2>/dev/null; then
            t=${def#"$room"/}; printf '%s\n' "${t%%/*}"; return 0
        fi
    done
}

mas_id_of() {   # <app>
    adam=$(mdls -name kMDItemAppStoreAdamID -raw "$1" 2>/dev/null)
    case "$adam" in ''|'(null)'|*[!0-9]*) adam= ;; esac
    if [ -z "$adam" ] && command -v mas >/dev/null 2>&1; then
        name=$(basename "$1" .app)
        adam=$(mas list 2>/dev/null | awk -v n="$name" '{ id = $1; $1 = ""; sub(/^ +/, ""); sub(/ +\(.*\)$/, ""); if ($0 == n) { print id; exit } }')
    fi
    printf '%s' "$adam"
}

status=0
for app in "$@"; do
    app=${app%/}
    plist="$app/Contents/Info.plist"
    if [ ! -f "$plist" ]; then echo "ERROR not an app: $app" >&2; status=1; continue; fi
    id=$(plist_get "$plist" CFBundleIdentifier)
    name=$(plist_get "$plist" CFBundleDisplayName); [ -n "$name" ] || name=$(plist_get "$plist" CFBundleName)
    [ -n "$name" ] || name=$(basename "$app" .app)
    ver=$(plist_get "$plist" CFBundleShortVersionString)
    build=$(plist_get "$plist" CFBundleVersion)
    minos=$(plist_get "$plist" LSMinimumSystemVersion)
    feed=$(plist_get "$plist" SUFeedURL)
    case "$feed" in https://*) ;; *) feed= ;; esac
    team=$(team_of "$app")
    source=
    if [ -f "$app/Contents/_MASReceipt/receipt" ]; then
        adam=$(mas_id_of "$app"); [ -n "$adam" ] && source="mas:$adam"
    fi
    if [ -z "$source" ]; then tok=$(cask_of "$(basename "$app")"); [ -n "$tok" ] && source="cask:$tok"; fi
    if [ -z "$source" ] && [ -n "$feed" ]; then source="sparkle:$feed"; fi
    printf '{"path":%s,"id":%s,"name":%s,"version":%s,"build":%s,"min_macos":%s,"feed":%s,"team":%s,"source":%s}\n' \
        "$(json_str "$app")" "$(json_str "$id")" "$(json_str "$name")" "$(json_str "$ver")" "$(json_str "$build")" \
        "$(json_str "$minos")" "$(json_str "$feed")" "$(json_str "$team")" "$(json_str "$source")"
done
exit "$status"
