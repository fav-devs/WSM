#!/bin/sh
# Relaxes or restores SIP for WSM's macOS guest by editing OpenCore's config.plist (the boot
# loader WSM ships on its own disk, opencore.qcow2), so the next boot runs with the chosen
# csr-active-config. Never use this on a real Mac: it is for the WSM virtual machine's own
# OpenCore disk only, and it refuses to run when no OpenCore config is found.
#
#   sudo -n sh wsm-sip.sh --status
#   sudo -n sh wsm-sip.sh --relax [--value 0x67] [--reboot]   SIP filesystem protection off next boot
#   sudo -n sh wsm-sip.sh --restore [--reboot]                back to the value saved by --relax
#   add --dry-run to print the changes only; --config <config.plist> edits that file (tests)
#
# How OpenCore applies it: NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > csr-active-config
# (4 bytes, little endian) is written at every boot, and listing the name under NVRAM > Delete for
# the same GUID makes OpenCore replace a value already stored in the firmware's NVRAM
# (OVMF_VARS.fd). The change takes effect at the next boot; macOS reads it as its SIP state.
#
# csr-active-config bits (xnu bsd/sys/csr.h):
#   0x001 UNTRUSTED_KEXTS   0x002 UNRESTRICTED_FS   0x004 TASK_FOR_PID     0x008 KERNEL_DEBUGGER
#   0x010 APPLE_INTERNAL    0x020 UNRESTRICTED_DTRACE 0x040 UNRESTRICTED_NVRAM 0x080 DEVICE_CONFIGURATION
#   0x100 ANY_RECOVERY_OS   0x200 UNAPPROVED_KEXTS  0x400 EXECUTABLE_POLICY_OVERRIDE 0x800 UNAUTHENTICATED_ROOT
# Writing TCC.db needs UNRESTRICTED_FS (0x002). The default 0x67 (0x1|0x2|0x4|0x20|0x40, what
# `csrutil disable` set before Big Sur) is used because TCC's own database protection is only
# documented as lifted with SIP "disabled"; try --value 0x2 to keep more protection. The sealed
# system volume stays sealed (0x800 is never set).
# Exit codes: 0 ok, 2 usage, 3 not root, 8 no OpenCore config found, 9 edit failed (restored).
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
[ -n "${WSM_SIP_TEST_PATH:-}" ] && PATH="$WSM_SIP_TEST_PATH:$PATH"
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82
KEY=csr-active-config
STATE_DIR=${WSM_SIP_STATE_DIR:-/Library/WSM/grants}
MODE=--status VALUE=0x67 DRY=0 REBOOT=0 CONFIG=""
while [ $# -gt 0 ]; do
    case "$1" in
        --status|--relax|--restore) MODE=$1; shift ;;
        --value) VALUE=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        --reboot) REBOOT=1; shift ;;
        --config) CONFIG=$2; shift 2 ;;
        *) echo "wsm-sip: unknown argument $1" >&2; exit 2 ;;
    esac
done
log() { echo "wsm-sip: $*"; }
die() { code=$1; shift; echo "wsm-sip: $*" >&2; exit "$code"; }
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
[ -n "$CONFIG" ] || [ "$(id -u)" = 0 ] || [ "$MODE" = --status ] || die 3 "run as root"

# 0x67 -> "ZwAAAA==" (4 bytes little endian, base64), validated.
to_b64() {
    v=$(printf '%d' "$1" 2>/dev/null) || die 2 "bad --value $1"
    [ "$v" -ge 0 ] && [ "$v" -le 4095 ] || die 2 "--value must be 0x0..0xfff"
    [ $((v & 0x800)) = 0 ] || die 2 "refusing 0x800 (unauthenticated root): WSM never needs it"
    # shellcheck disable=SC2059
    printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $((v & 255)) $((v >> 8 & 255)) 0 0)" | base64 | tr -d '\n'
}

MOUNTED=""
cleanup() { [ -n "$MOUNTED" ] && diskutil unmount "$MOUNTED" >/dev/null 2>&1; return 0; }
trap cleanup EXIT

# The OpenCore ESP: an EFI partition holding EFI/OC/config.plist (WSM's disk is labelled OPENCORE).
find_config() {
    [ -n "$CONFIG" ] && { [ -f "$CONFIG" ] && echo "$CONFIG"; return; }
    for dev in $(diskutil list 2>/dev/null | awk '/EFI/ && /disk[0-9]+s[0-9]+$/ {print $NF}'); do
        mp=$(diskutil info "$dev" 2>/dev/null | sed -n 's/^ *Mount Point: *//p')
        if [ -z "$mp" ]; then
            diskutil mount "$dev" >/dev/null 2>&1 || continue
            mp=$(diskutil info "$dev" 2>/dev/null | sed -n 's/^ *Mount Point: *//p')
            [ -n "$mp" ] || continue
            if [ -f "$mp/EFI/OC/config.plist" ]; then MOUNTED=$dev; echo "$mp/EFI/OC/config.plist"; return; fi
            diskutil unmount "$dev" >/dev/null 2>&1 || true
        elif [ -f "$mp/EFI/OC/config.plist" ]; then echo "$mp/EFI/OC/config.plist"; return; fi
    done
}

current() {   # base64 of the configured value, or empty
    plutil -extract "NVRAM.Add.$GUID.$KEY" raw -o - "$1" 2>/dev/null || true
}

set_value() {   # <config> <base64>
    cfg=$1 b64=$2
    if [ "$DRY" = 1 ]; then echo "would set NVRAM.Add.$GUID.$KEY = $b64 and list it in NVRAM.Delete.$GUID in $cfg"; return 0; fi
    cp -p "$cfg" "$cfg.wsm-tmp-backup"
    ok=1
    # xml1, not raw/json: works for dictionaries and data values alike.
    if plutil -extract "NVRAM.Add.$GUID" xml1 -o - "$cfg" >/dev/null 2>&1; then
        plutil -replace "NVRAM.Add.$GUID.$KEY" -data "$b64" "$cfg" || ok=0
    else
        plutil -insert "NVRAM.Add.$GUID" -dictionary "$cfg" && plutil -insert "NVRAM.Add.$GUID.$KEY" -data "$b64" "$cfg" || ok=0
    fi
    if [ "$ok" = 1 ]; then
        dl=$(plutil -extract "NVRAM.Delete.$GUID" xml1 -o - "$cfg" 2>/dev/null || echo none)
        case "$dl" in
            *"<string>$KEY</string>"*) ;;
            none) { plutil -insert "NVRAM.Delete.$GUID" -array "$cfg" && plutil -insert "NVRAM.Delete.$GUID" -string "$KEY" -append "$cfg"; } || ok=0 ;;
            *) plutil -insert "NVRAM.Delete.$GUID" -string "$KEY" -append "$cfg" || ok=0 ;;
        esac
    fi
    if [ "$ok" = 1 ] && plutil -lint "$cfg" >/dev/null && [ "$(current "$cfg")" = "$b64" ]; then
        rm -f "$cfg.wsm-tmp-backup"
        return 0
    fi
    mv "$cfg.wsm-tmp-backup" "$cfg"
    die 9 "editing $cfg failed; the original was put back"
}

cfg=$(find_config)
[ -n "$cfg" ] || die 8 "no OpenCore config.plist found (is this WSM's virtual machine?)"
log "OpenCore config: $cfg"
cur=$(current "$cfg")
case "$MODE" in
--status)
    log "configured csr-active-config: ${cur:-not set}"
    log "running system: $(csrutil status 2>/dev/null | head -n 1)"
    ;;
--relax)
    new=$(to_b64 "$VALUE")
    run mkdir -p "$STATE_DIR"
    # Remember what was there before the first relax, for --restore (never overwritten).
    if [ ! -f "$STATE_DIR/csr-before-relax" ]; then
        if [ "$DRY" = 1 ]; then echo "would save '${cur:-unset}' to $STATE_DIR/csr-before-relax"
        else printf '%s\n' "${cur:-unset}" > "$STATE_DIR/csr-before-relax"; cp -p "$cfg" "$STATE_DIR/opencore-config.plist.orig"; fi
    fi
    if [ "$cur" = "$new" ]; then log "already set to $VALUE"
    else set_value "$cfg" "$new"; log "csr-active-config = $VALUE from the next boot"; fi
    ;;
--restore)
    saved=$(cat "$STATE_DIR/csr-before-relax" 2>/dev/null || echo AAAAAA==)
    [ "$saved" = unset ] && saved=AAAAAA==          # no explicit value before: SIP fully on
    if [ "$cur" = "$saved" ]; then log "already restored"
    else set_value "$cfg" "$saved"; log "csr-active-config restored ($saved) from the next boot"; fi
    [ "$DRY" = 1 ] || rm -f "$STATE_DIR/csr-before-relax"
    ;;
esac
cleanup; MOUNTED=""
if [ "$REBOOT" = 1 ] && [ "$MODE" != --status ]; then run shutdown -r now; fi
