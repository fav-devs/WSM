#!/bin/sh
# What a Mac installer file holds, before installing it (docs/app-library.md, "Open with WSM").
#
#   wsm-lib-inspect.sh inspect <file> <icon dir>   list the apps and packages in a .dmg/.pkg/.mpkg/.zip/.tar(.gz)/.app
#   wsm-lib-inspect.sh attach <dmg> <mount point>  mount read-only (license prompts accepted): MOUNT <path>
#   wsm-lib-inspect.sh detach <mount point>
#   wsm-lib-inspect.sh meta <app>...               one JSON line per app (wsm-lib-meta.sh)
#
# inspect output (tab-separated):
#   SHA256 <hex>
#   KIND dmg|pkg|zip|tar|app
#   ITEM app <bundle id> <name> <version> <path inside> <icon png or ->
#   ITEM pkg <package id or -> <title> <version or -> <path inside> -
# Errors: ERROR <text> on stderr, exit status 1. Nothing is installed or changed; a disk image is detached again.
set -u
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source-path=SCRIPTDIR source=wsm-lib-common.sh
. "$here/wsm-lib-common.sh"

fail() { echo "ERROR $*" >&2; exit 1; }
tab=$(printf '\t')
work=
mounted=
# shellcheck disable=SC2317,SC2329  # called by the trap
cleanup() { [ -n "$mounted" ] && dmg_detach "$mounted"; [ -n "$work" ] && rm -rf "$work"; return 0; }
trap cleanup EXIT INT TERM

clean() { printf '%s' "$1" | tr '\t\n\r' '   '; }   # a field must not break the line
item() { printf 'ITEM%s%s%s%s%s%s%s%s%s%s%s%s\n' "$tab" "$1" "$tab" "$(clean "$2")" "$tab" "$(clean "$3")" "$tab" "$(clean "$4")" "$tab" "$(clean "$5")" "$tab" "$6"; }

# An app found in a folder: its id, name, version and a PNG of its icon.
app_item() {   # <app> <path shown> <icon dir>
    plist="$1/Contents/Info.plist"
    id=$(plist_get "$plist" CFBundleIdentifier)
    [ -n "$id" ] || return 0
    name=$(plist_get "$plist" CFBundleDisplayName); [ -n "$name" ] || name=$(plist_get "$plist" CFBundleName)
    [ -n "$name" ] || name=$(basename "$1" .app)
    ver=$(plist_get "$plist" CFBundleShortVersionString); [ -n "$ver" ] || ver=$(plist_get "$plist" CFBundleVersion)
    png=-
    icon=$(plist_get "$plist" CFBundleIconFile)
    if [ -n "$icon" ]; then
        case "$icon" in *.icns) ;; *) icon="$icon.icns" ;; esac
        case "$id" in *[!A-Za-z0-9._-]*) ;; *)
            if [ -f "$1/Contents/Resources/$icon" ] && sips -s format png "$1/Contents/Resources/$icon" --out "$3/inspect-$id.png" >/dev/null 2>&1; then
                png="$3/inspect-$id.png"
            fi ;;
        esac
    fi
    item app "$id" "$name" "${ver:--}" "$2" "$png"
}

pkg_item() {   # <pkg> <path shown>
    title=$(installer -pkginfo -pkg "$1" 2>/dev/null | head -n 1)
    [ -n "$title" ] || title=$(basename "$1")
    item pkg - "$title" - "$2" -
    # Apps the package puts in /Applications (flat packages; nothing for old bundle packages).
    pkgutil --payload-files "$1" 2>/dev/null | sed -n 's|^\./Applications/\([^/]*\.app\)$|\1|p' | while IFS= read -r a; do
        item app - "$(basename "$a" .app)" - "$2:/Applications/$a" -
    done
}

scan_dir() {   # <dir> <prefix shown> <icon dir>: apps first; a folder without apps lists its packages
    found=0
    for a in "$1"/*.app "$1"/*/*.app; do
        [ -d "$a" ] || continue
        [ -L "$a" ] && continue
        [ -L "$(dirname "$a")" ] && continue
        app_item "$a" "$2${a#"$1"/}" "$3"; found=1
    done
    [ "$found" = 1 ] && return 0
    for p in "$1"/*.pkg "$1"/*.mpkg "$1"/*/*.pkg "$1"/*/*.mpkg; do
        [ -e "$p" ] || continue
        [ -L "$p" ] && continue
        pkg_item "$p" "$2${p#"$1"/}"; found=1
    done
    [ "$found" = 1 ] || fail "no Mac app or installer package was found inside"
}

inspect() {
    f=$1; icons=$2
    [ -e "$f" ] || fail "file not found"
    mkdir -p "$icons" || fail "cannot create $icons"
    work=$(mktemp -d "${TMPDIR:-/tmp}/wsm-inspect.XXXXXX") || fail "no temporary folder"
    lower=$(printf '%s' "$f" | tr '[:upper:]' '[:lower:]')
    case "$lower" in */) lower=${lower%/} ;; esac
    if [ -f "$f" ]; then printf 'SHA256 %s\n' "$(sha256_of "$f")"; fi
    case "$lower" in
        *.dmg)
            echo "KIND dmg"
            mounted=$(dmg_attach "$f" "$work/mnt") || { mounted=; fail "the disk image couldn't be opened"; }
            scan_dir "$mounted" "" "$icons" ;;
        *.pkg|*.mpkg)
            echo "KIND pkg"
            pkg_item "$f" "$(basename "$f")" ;;
        *.zip)   # archives: only each app's Info.plist is unpacked
            echo "KIND zip"
            unzip -Z1 "$f" 2>/dev/null | grep -E '^([^/]+/)?[^/]+\.app/Contents/Info\.plist$' | grep -v '^__MACOSX/' > "$work/plists"
            [ -s "$work/plists" ] || fail "no Mac app was found inside"
            n=0
            while IFS= read -r entry; do
                n=$((n + 1)); d="$work/z$n/$(dirname "$(dirname "$entry")")"
                mkdir -p "$d/Contents"
                unzip -p "$f" "$entry" > "$d/Contents/Info.plist" 2>/dev/null || continue
                app_item "$d" "$(dirname "$(dirname "$entry")")" "$icons"
            done < "$work/plists" ;;
        *.tar|*.tar.gz|*.tgz|*.tar.bz2|*.tar.xz)
            echo "KIND tar"
            tar -tf "$f" 2>/dev/null | sed 's|^\./||' | grep -E '^([^/]+/)?[^/]+\.app/Contents/Info\.plist$' > "$work/plists"
            [ -s "$work/plists" ] || fail "no Mac app was found inside"
            mkdir -p "$work/t"
            # Only the property lists come out of the archive.
            while IFS= read -r entry; do
                tar -xf "$f" -C "$work/t" "$entry" 2>/dev/null || tar -xf "$f" -C "$work/t" "./$entry" 2>/dev/null || continue
                app_item "$work/t/$(dirname "$(dirname "$entry")")" "$(dirname "$(dirname "$entry")")" "$icons"
            done < "$work/plists" ;;
        *.app)
            echo "KIND app"
            [ -d "$f" ] || fail "an .app must be a folder"
            app_item "$f" "$(basename "$f")" "$icons" ;;
        *)
            if [ -d "$f" ]; then echo "KIND folder"; scan_dir "$f" "" "$icons"
            else fail "this isn't a Mac app, disk image or package"; fi ;;
    esac
}

cmd=${1:-}
case "$cmd" in
    inspect) [ $# -eq 3 ] || fail "usage: inspect <file> <icon dir>"; inspect "$2" "$3" ;;
    attach) [ $# -eq 3 ] || fail "usage: attach <dmg> <mount point>"
            m=$(dmg_attach "$2" "$3") || fail "the disk image couldn't be opened"; printf 'MOUNT %s\n' "$m" ;;
    detach) [ $# -eq 2 ] || fail "usage: detach <mount point>"; dmg_detach "$2" ;;
    meta) shift; exec sh "$here/wsm-lib-meta.sh" "$@" ;;
    *) echo "usage: wsm-lib-inspect.sh inspect|attach|detach|meta ..." >&2; exit 2 ;;
esac
