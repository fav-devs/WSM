#!/bin/sh
# Creates (once) the self-signed code-signing identity "WSM Dev Signing" in a dedicated keychain,
# so guest helpers keep the same designated requirement across rebuilds and TCC grants survive.
# Runs as the runtime user in the guest (over ssh is fine: nothing touches the login keychain).
#
#   sh wsm-signing.sh [--dry-run]     create if missing, print the identity's SHA-1
#   sh wsm-signing.sh --show          print the SHA-1 (exit 1 if there is none)
#   sh wsm-signing.sh --remove        delete the keychain and its password file
#
# Files: ~/Library/Keychains/wsmsign.keychain-db (the keychain) and
# ~/Library/Application Support/WSM/wsmsign.pass (its random password, mode 0600). The key never
# leaves the guest. The certificate is not trusted system-wide (not needed: codesign signs by SHA-1,
# TCC checks "certificate leaf = H<sha1>").
set -eu
KC="$HOME/Library/Keychains/wsmsign.keychain-db"
PASSFILE="$HOME/Library/Application Support/WSM/wsmsign.pass"
NAME="WSM Dev Signing"
MODE=create DRY=0
for a in "$@"; do
    case "$a" in
        --dry-run) DRY=1 ;;
        --show) MODE=show ;;
        --remove) MODE=remove ;;
        *) echo "usage: $0 [--dry-run|--show|--remove]" >&2; exit 2 ;;
    esac
done
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
sha1() { [ -f "$KC" ] && security find-identity -p codesigning "$KC" 2>/dev/null | awk -v n="\"$NAME\"" 'index($0, n) {print $2; exit}'; }

case "$MODE" in
show) s=$(sha1 || true); [ -n "$s" ] && echo "$s" || exit 1; exit 0 ;;
remove)
    run security delete-keychain "$KC" 2>/dev/null || true
    run rm -f "$PASSFILE"
    exit 0 ;;
esac

existing=$(sha1 || true)
if [ -n "$existing" ]; then echo "$existing"; exit 0; fi

umask 077
work=$(mktemp -d /tmp/wsm-signing.XXXXXX)
trap 'rm -rf "$work"' EXIT
run mkdir -p "$(dirname "$PASSFILE")"
if [ ! -f "$PASSFILE" ]; then
    if [ "$DRY" = 1 ]; then echo "would create $PASSFILE"; else openssl rand -hex 24 > "$PASSFILE"; fi
fi
PW=$( [ -f "$PASSFILE" ] && cat "$PASSFILE" || echo dry-run)
cat > "$work/req.cnf" <<CNF
[req]
distinguished_name = dn
x509_extensions = ext
prompt = no
[dn]
CN = $NAME
O = WSM
[ext]
basicConstraints = critical, CA:false
keyUsage = critical, digitalSignature
extendedKeyUsage = critical, codeSigning
subjectKeyIdentifier = hash
CNF
run openssl req -new -x509 -nodes -newkey rsa:2048 -sha256 -days 3650 -config "$work/req.cnf" \
    -keyout "$work/key.pem" -out "$work/cert.pem"
# -legacy is not understood by LibreSSL (macOS's openssl) and not needed there.
run openssl pkcs12 -export -inkey "$work/key.pem" -in "$work/cert.pem" -name "$NAME" \
    -passout "pass:$PW" -out "$work/id.p12"
[ -f "$KC" ] || run security create-keychain -p "$PW" "$KC"
run security unlock-keychain -p "$PW" "$KC"
run security set-keychain-settings "$KC"                # no auto-lock
run security import "$work/id.p12" -k "$KC" -P "$PW" -T /usr/bin/codesign
# Lets codesign use the key without a GUI prompt (works over ssh).
run security set-key-partition-list -S apple-tool:,apple: -s -k "$PW" "$KC" >/dev/null
if [ "$DRY" = 1 ]; then echo "would print the new identity's SHA-1"; else sha1; fi
