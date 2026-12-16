#!/bin/sh
# Signs one file (binary or .app) with the stable "WSM Dev Signing" identity, or ad hoc when the
# identity does not exist (with a warning: TCC grants then break on every rebuild).
#   sh wsm-sign-file.sh <file> <identifier> [--dry-run]
# Identity: $WSM_SIGN_IDENTITY (+ $WSM_SIGN_KEYCHAIN), else the one made by wsm-signing.sh.
set -eu
[ $# -ge 2 ] || { echo "usage: $0 <file> <identifier> [--dry-run]" >&2; exit 2; }
F=$1 ID=$2 DRY=0
[ "${3:-}" = --dry-run ] && DRY=1
KC=${WSM_SIGN_KEYCHAIN:-$HOME/Library/Keychains/wsmsign.keychain-db}
PASSFILE="$HOME/Library/Application Support/WSM/wsmsign.pass"
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
ident=${WSM_SIGN_IDENTITY:-}
if [ -z "$ident" ] && [ -f "$KC" ]; then
    # The keychain is locked again after every reboot.
    [ -f "$PASSFILE" ] && run security unlock-keychain -p "$(cat "$PASSFILE")" "$KC"
    ident=$(security find-identity -p codesigning "$KC" 2>/dev/null | awk '/"WSM Dev Signing"/ {print $2; exit}')
fi
if [ -n "$ident" ]; then
    # No hardened runtime: the helpers dlsym private symbols and are not notarized anyway.
    run codesign --force --timestamp=none -s "$ident" --keychain "$KC" -i "$ID" "$F"
else
    echo "warning: no WSM Dev Signing identity (run grants/wsm-signing.sh); signing $F ad hoc" >&2
    run codesign --force -s - -i "$ID" "$F"
fi
