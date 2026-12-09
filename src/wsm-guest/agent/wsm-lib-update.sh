#!/bin/sh
# Updates of installed Mac apps (docs/app-library.md). Runs as the Mac user; sudo -n only to replace a bundle the user
# can't write. Never asks for a password and never starts anything on its own: wsmd decides when it runs.
#
#   wsm-lib-update.sh check    --app <path> --source <source> [--pin <version>] [--sha <sha256 of the last download>]
#   wsm-lib-update.sh apply    --app <path> --source <source> [--pin <version>] [--sha <hex>] [--dry-run]
#   wsm-lib-update.sh rollback --app <path> [--dry-run]
#
# Sources (wsm-lib-meta.sh finds them; wsm.toml [[apps.install]] source = ... names them):
#   cask:<token>    brew upgrade --cask              mas:<id>   mas upgrade
#   sparkle:<feed>  the app's appcast (https; empty: the app's SUFeedURL); the newest item is downloaded and swapped in
#   url:https://... the same download again; an update when its contents changed and hold a newer version
#   builtin:..., file:..., ""   no update source
#
# Output lines: CURRENT <version> <build>, LATEST <version> <build>, UPDATE yes|no|unknown, REASON <text>,
#   DOWNLOAD <url>, SHA256 <hex>, STAGE <text>, BACKUP <path>, RESULT ok|nothing|fail <text>.
# apply first moves the installed bundle to a backup (the two newest are kept), quits the app, updates, checks the new
# bundle (code signature valid, same developer Team ID), and puts the backup back if anything fails. rollback restores
# the newest backup.
set -u
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source-path=SCRIPTDIR source=wsm-lib-common.sh
. "$here/wsm-lib-common.sh"
BACKUPS=${WSM_BACKUP_DIR:-$HOME/Library/Application Support/WSM/app-backups}
KEEP=${WSM_BACKUP_KEEP:-2}

cmd=${1:-}; [ $# -gt 0 ] && shift
app=; source=; pin=; sha=; dry=0
while [ $# -gt 0 ]; do
    case "$1" in
        --app) app=${2%/}; shift ;;
        --source) source=$2; shift ;;
        --pin) pin=$2; shift ;;
        --sha) sha=$2; shift ;;
        --dry-run) dry=1 ;;
        *) echo "unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
case "$cmd" in check|apply|rollback) ;; *) echo "usage: wsm-lib-update.sh check|apply|rollback --app <path> [--source <source>]" >&2; exit 2 ;; esac
[ -n "$app" ] || { echo "--app is required" >&2; exit 2; }

work=; mounted=
# shellcheck disable=SC2317,SC2329  # called by the trap
cleanup() { [ -n "$mounted" ] && dmg_detach "$mounted"; [ -n "$work" ] && rm -rf "$work"; return 0; }
trap cleanup EXIT INT TERM
finish() { echo "RESULT $1 $2"; [ "$1" = fail ] && exit 1; exit 0; }
stage() { echo "STAGE $*"; }
newwork() { [ -n "$work" ] || work=$(mktemp -d "${TMPDIR:-/tmp}/wsm-update.XXXXXX") || finish fail "no temporary folder"; }

plist="$app/Contents/Info.plist"
[ -f "$plist" ] || finish fail "$app is not an installed app"
id=$(plist_get "$plist" CFBundleIdentifier)
case "$id" in ''|*[!A-Za-z0-9._-]*) finish fail "$app has no usable bundle id" ;; esac
name=$(plist_get "$plist" CFBundleName); [ -n "$name" ] || name=$(basename "$app" .app)
cur=$(plist_get "$plist" CFBundleShortVersionString); build=$(plist_get "$plist" CFBundleVersion)
[ -n "$cur" ] || cur=$build
echo "CURRENT ${cur:--} ${build:--}"

download() {   # <url> <file>
    case "$1" in https://*) ;; *) return 1 ;; esac
    curl -fsSL --proto '=https' --max-time 3600 -o "$2" "$1"
}

# Appcast items, newest decided by the caller: <short version> TAB <build> TAB <url> TAB <minimum macOS>.
# Items on a beta channel are left out. Plain awk: no XML tools needed.
appcast_items() {
    awk 'function attr(t, n,   v) {
            if (match(t, n "=\"[^\"]*\"")) return substr(t, RSTART + length(n) + 2, RLENGTH - length(n) - 3)
            if (match(t, n "='"'"'[^'"'"']*'"'"'")) return substr(t, RSTART + length(n) + 2, RLENGTH - length(n) - 3)
            return ""
        }
        function elem(t, n) {
            if (match(t, "<" n ">[^<]*</" n ">")) return substr(t, RSTART + length(n) + 2, RLENGTH - 2 * length(n) - 5)
            return ""
        }
        { doc = doc " " $0 }
        END {
            n = split(doc, items, "<item")
            for (i = 2; i <= n; i++) {
                it = items[i]; sub(/<\/item>.*/, "", it)
                if (it ~ /<sparkle:channel>/) continue
                enc = ""; if (match(it, /<enclosure[^>]*>/)) enc = substr(it, RSTART, RLENGTH)
                url = attr(enc, "url"); gsub(/&amp;/, "\\&", url)
                b = attr(enc, "sparkle:version"); s = attr(enc, "sparkle:shortVersionString")
                if (b == "") b = elem(it, "sparkle:version")
                if (s == "") s = elem(it, "sparkle:shortVersionString")
                if (s == "") s = b
                if (url != "" && s != "") printf "%s\t%s\t%s\t%s\n", s, b, url, elem(it, "sparkle:minimumSystemVersion")
            }
        }' "$1"
}

# Sets latest, latest_build, update (yes|no|unknown), reason, url.
latest=; latest_build=; update=unknown; reason=; url=
check() {
    case "$source" in
        cask:*)
            tok=${source#cask:}
            case "$tok" in ''|-*|*[!A-Za-z0-9@+._-]*) finish fail "bad cask name" ;; esac
            brew=$(command -v brew 2>/dev/null || true)
            [ -n "$brew" ] || { update=unknown; reason="Homebrew is not installed"; return; }
            line=$(HOMEBREW_NO_AUTO_UPDATE=1 "$brew" outdated --cask --greedy --verbose "$tok" 2>/dev/null | head -n 1)
            if [ -n "$line" ]; then latest=${line##*!= }; update=yes
            else latest=$cur; update=no; reason="up to date"; fi ;;
        mas:*)
            adam=${source#mas:}
            case "$adam" in ''|*[!0-9]*) finish fail "bad App Store id" ;; esac
            command -v mas >/dev/null 2>&1 || { update=unknown; reason="mas (the App Store command line tool) is not installed"; return; }
            line=$(mas outdated 2>/dev/null | awk -v id="$adam" '$1 == id { print; exit }')
            if [ -n "$line" ]; then latest=$(printf '%s' "$line" | sed -n 's/.*-> *\([^)]*\)).*/\1/p'); update=yes
            else latest=$cur; update=no; reason="up to date"; fi ;;
        sparkle:*)
            feed=${source#sparkle:}
            [ -n "$feed" ] || feed=$(plist_get "$plist" SUFeedURL)
            case "$feed" in https://*) ;; *) update=unknown; reason="the app has no https update feed"; return ;; esac
            newwork
            download "$feed" "$work/appcast.xml" || { update=unknown; reason="the update feed could not be read"; return; }
            os=$(sw_vers -productVersion 2>/dev/null || echo 99)
            best_s=; best_b=; best_u=
            tab=$(printf '\t')
            while IFS="$tab" read -r s b u m; do
                [ -n "$m" ] && newer "$m" "$os" && continue           # needs a newer macOS
                case "$u" in https://*) ;; *) continue ;; esac
                if [ -z "$best_s" ]; then best_s=$s; best_b=$b; best_u=$u; continue; fi
                if [ -n "$b" ] && [ -n "$best_b" ]; then newer "$b" "$best_b" && { best_s=$s; best_b=$b; best_u=$u; }
                else newer "$s" "$best_s" && { best_s=$s; best_b=$b; best_u=$u; }; fi
            done <<ITEMS
$(appcast_items "$work/appcast.xml")
ITEMS
            [ -n "$best_s" ] || { update=unknown; reason="the update feed lists no version for this Mac"; return; }
            latest=$best_s; latest_build=$best_b; url=$best_u
            if [ -n "$best_b" ] && [ -n "$build" ]; then
                if newer "$best_b" "$build"; then update=yes; else update=no; reason="up to date"; fi
            elif newer "$best_s" "$cur"; then update=yes; else update=no; reason="up to date"; fi ;;
        url:*)
            url=${source#url:}
            case "$url" in https://*) ;; *) update=unknown; reason="only https downloads are used"; return ;; esac
            newwork
            stage "Downloading $(basename "$url")"
            download "$url" "$work/download" || { update=unknown; reason="the download failed"; return; }
            got=$(sha256_of "$work/download"); echo "SHA256 $got"
            if [ -n "$sha" ] && [ "$got" = "$sha" ]; then update=no; reason="the download has not changed"
            else update=unknown; reason="the download changed; its version is known once it is opened"; fi ;;
        *)
            update=no; reason="no update source (installed from a file or part of macOS)" ;;
    esac
    if [ "$update" = yes ] && [ -n "$pin" ] && [ -n "$latest" ] && newer "$latest" "$pin"; then
        update=no; reason="pinned to $pin"
    fi
}

backup() {   # prints the backup folder
    stamp=$(date +%Y%m%d%H%M%S)
    dir="$BACKUPS/$id/$(printf '%s' "${cur:-unknown}" | tr -c 'A-Za-z0-9._' '_')-$stamp"
    mkdir -p "$dir" || return 1
    ditto "$app" "$dir/$(basename "$app")" || { rm -rf "$dir"; return 1; }
    printf '%s\n' "$dir"
    # Keep the newest backups only.
    # shellcheck disable=SC2012  # names are ours: <version>-<timestamp>
    ls -1d "$BACKUPS/$id"/*-[0-9]* 2>/dev/null | awk -F- '{ print $NF "\t" $0 }' | sort -r | cut -f2- | tail -n +"$((KEEP + 1))" |
        while IFS= read -r old; do rm -rf "$old"; done
}

# Puts <new bundle> where the app is. The old one is kept until the new one is in place.
swap_in() {   # <new bundle>
    parent=$(dirname "$app")
    as_owner "$parent" ditto "$1" "$app.wsm-new" || return 1
    as_owner "$parent" mv "$app" "$app.wsm-old" || { as_owner "$parent" rm -rf "$app.wsm-new"; return 1; }
    if ! as_owner "$parent" mv "$app.wsm-new" "$app"; then as_owner "$parent" mv "$app.wsm-old" "$app"; return 1; fi
    as_owner "$parent" rm -rf "$app.wsm-old"
    as_owner "$parent" xattr -dr com.apple.quarantine "$app" 2>/dev/null
    return 0
}

restore() {   # <backup dir>
    b="$1/$(basename "$app")"
    [ -d "$b" ] || return 1
    parent=$(dirname "$app")
    [ -e "$app" ] && as_owner "$parent" rm -rf "$app"
    as_owner "$parent" ditto "$b" "$app"
}

# A downloaded update: finds the same app inside, checks it, swaps it in. Packages run Apple's installer.
replace_from() {   # <file> <file name>
    lower=$(printf '%s' "$2" | tr '[:upper:]' '[:lower:]')
    new=
    case "$lower" in
        *.dmg) mounted=$(dmg_attach "$1" "$work/mnt") || { mounted=; return 2; }; new=$(find_app "$mounted" "$id") ;;
        *.zip) mkdir -p "$work/x"; ditto -x -k "$1" "$work/x" || return 2; new=$(find_app "$work/x" "$id") ;;
        *.tar|*.tar.gz|*.tgz|*.tar.bz2|*.tar.xz) mkdir -p "$work/x"; tar -xf "$1" -C "$work/x" || return 2; new=$(find_app "$work/x" "$id") ;;
        *.pkg|*.mpkg) mv "$1" "$work/update.pkg"; sh "$here/wsm-lib-pkg.sh" install "$work/update.pkg" >/dev/null || return 4; return 0 ;;
        *) return 2 ;;
    esac
    [ -n "$new" ] || return 3
    nver=$(plist_get "$new/Contents/Info.plist" CFBundleShortVersionString); nbuild=$(plist_get "$new/Contents/Info.plist" CFBundleVersion)
    if [ -n "$nbuild" ] && [ -n "$build" ]; then newer "$nbuild" "$build" || return 5
    else newer "${nver:-0}" "${cur:-0}" || return 5; fi
    codesign --verify --deep --strict "$new" >/dev/null 2>&1 || return 6
    old_team=$(team_of "$app"); new_team=$(team_of "$new")
    [ -z "$old_team" ] || [ "$old_team" = "$new_team" ] || return 7
    swap_in "$new" || return 8
    return 0
}

if [ "$cmd" = rollback ]; then
    # shellcheck disable=SC2012
    last=$(ls -1d "$BACKUPS/$id"/*-[0-9]* 2>/dev/null | awk -F- '{ print $NF "\t" $0 }' | sort -r | head -n 1 | cut -f2-)
    [ -n "$last" ] || finish fail "there is no earlier version of $name to go back to"
    bver=$(plist_get "$last/$(basename "$app")/Contents/Info.plist" CFBundleShortVersionString)
    [ "$dry" = 1 ] && finish ok "would put back $name ${bver:-}"
    was=1; quit_app "$id" "$app" && was=0
    restore "$last" || finish fail "could not put back $name ${bver:-}"
    rm -rf "$last"
    [ "$was" = 0 ] && open -b "$id" >/dev/null 2>&1
    finish ok "put back $name ${bver:-}"
fi

check
echo "LATEST ${latest:--} ${latest_build:--}"
echo "UPDATE $update"
[ -n "$reason" ] && echo "REASON $reason"
[ -n "$url" ] && echo "DOWNLOAD $url"
[ "$cmd" = check ] && exit 0

[ "$update" = no ] && finish nothing "$reason"
[ "$update" = unknown ] && case "$source" in url:*) ;; *) finish fail "$reason" ;; esac
if [ "$dry" = 1 ]; then finish ok "would update $name from $cur to ${latest:-the downloaded version}"; fi

stage "Keeping a copy of $name $cur"
bdir=$(backup) || finish fail "could not keep a copy of $name, so it was not updated"
echo "BACKUP $bdir"
was=1; quit_app "$id" "$app" && was=0
rc=0
case "$source" in
    cask:*) stage "brew upgrade --cask $tok"
            HOMEBREW_NO_AUTO_UPDATE=1 brew upgrade --cask "$tok" </dev/null >/dev/null 2>&1 || rc=9 ;;
    mas:*) stage "Updating from the App Store"
           mas upgrade "$adam" </dev/null >/dev/null 2>&1 || rc=9 ;;
    sparkle:*) newwork; stage "Downloading $name $latest"
               fname=$(basename "${url%%\?*}")
               if download "$url" "$work/$fname"; then replace_from "$work/$fname" "$fname" || rc=$?; else rc=1; fi ;;
    url:*) fname=$(basename "${url%%\?*}")
           [ -f "$work/download" ] && mv "$work/download" "$work/$fname"
           replace_from "$work/$fname" "$fname" || rc=$? ;;
esac
case "$rc" in
    0) ;;
    5) [ "$was" = 0 ] && open -b "$id" >/dev/null 2>&1; finish nothing "the download holds no newer version of $name" ;;
    *) why="the update failed"
       case "$rc" in
           1) why="the download failed" ;; 2) why="the download couldn't be opened" ;; 3) why="the download does not contain $name" ;;
           4) why="the package installer failed" ;; 6) why="the new version's code signature is not valid" ;;
           7) why="the new version is signed by a different developer" ;; 8) why="the new version couldn't be put in place" ;;
       esac
       restore "$bdir" >/dev/null 2>&1
       [ "$was" = 0 ] && open -b "$id" >/dev/null 2>&1
       finish fail "$why; $name $cur was kept" ;;
esac
nver=$(plist_get "$plist" CFBundleShortVersionString)
[ -f "$plist" ] || { restore "$bdir"; finish fail "the update removed $name; $cur was put back"; }
[ "$was" = 0 ] && open -b "$id" >/dev/null 2>&1
finish ok "updated $name from $cur to ${nver:-$latest}"
