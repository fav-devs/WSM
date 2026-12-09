#!/bin/sh
# Installs a macOS installer package with Apple's installer, as root through passwordless sudo (never a password
# prompt: without it, the install fails with a clear message). docs/app-library.md.
#
#   wsm-lib-pkg.sh install <pkg> [--dry-run]
#
# Output: STAGE <text>; APP <path> for each app the package created or replaced; RESULT ok|fail <text>.
set -u
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source-path=SCRIPTDIR source=wsm-lib-common.sh
. "$here/wsm-lib-common.sh"
APPS_DIR=${WSM_APPS_DIR:-/Applications}

if [ "${1:-}" != install ] || [ $# -lt 2 ]; then echo "usage: wsm-lib-pkg.sh install <pkg> [--dry-run]" >&2; exit 2; fi
pkg=$2; dry=0
[ "${3:-}" = --dry-run ] && dry=1
case "$pkg" in *.pkg|*.mpkg|*.PKG|*.MPKG) ;; *) echo "RESULT fail not an installer package"; exit 1 ;; esac
[ -e "$pkg" ] || { echo "RESULT fail package not found"; exit 1; }

title=$(installer -pkginfo -pkg "$pkg" 2>/dev/null | head -n 1)
[ -n "$title" ] || title=$(basename "$pkg")
if [ "$dry" = 1 ]; then
    echo "STAGE Would run: installer -pkg $(basename "$pkg") -target /"
    echo "RESULT ok would install $title"
    exit 0
fi
if ! sudo -n true 2>/dev/null; then
    echo "RESULT fail installing a package needs passwordless sudo for the Mac user, which this Mac doesn't allow"
    exit 1
fi
marker=$(mktemp "${TMPDIR:-/tmp}/wsm-pkg.XXXXXX") || { echo "RESULT fail no temporary file"; exit 1; }
sleep 1
echo "STAGE Running the installer for $title"
log=$(mktemp "${TMPDIR:-/tmp}/wsm-pkg-log.XXXXXX")
# shellcheck disable=SC2024  # the log is the user's own file on purpose
if sudo -n installer -pkg "$pkg" -target / >"$log" 2>&1; then
    for a in "$APPS_DIR"/*.app "$APPS_DIR"/*/*.app; do
        [ -d "$a" ] || continue
        [ -n "$(find "$a" -maxdepth 0 -newer "$marker" 2>/dev/null)" ] && printf 'APP %s\n' "$a"
    done
    rm -f "$marker" "$log"
    echo "RESULT ok installed $title"
    exit 0
fi
why=$(grep -i 'error' "$log" | tail -n 1 | tr '\t' ' ')
rm -f "$marker" "$log"
echo "RESULT fail the installer failed for $title${why:+: $why}"
exit 1
