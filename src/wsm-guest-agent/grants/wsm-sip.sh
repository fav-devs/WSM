#!/bin/sh
# SIP (System Integrity Protection) for WSM's macOS guest, set by editing OpenCore's config.plist (the boot
# loader WSM ships on its own disk, opencore.qcow2), so the next boot runs with the chosen csr-active-config.
# Never use this on a real Mac: it is for the WSM virtual machine's own OpenCore disk only, and it refuses to
# run when no OpenCore config is found. Run through `wsmg sip` (which does the sudo -n); docs/sip.md.
#
# The user's setting (the Manager's "System Integrity Protection" toggle, `wsm sip on|off`):
#   wsmg sip status [--json]          configured value (OpenCore), the value this boot runs with, csrutil
#   wsmg sip off [--value 0x67]       SIP off from the next start of the VM
#   wsmg sip on                       SIP on (00000000) from the next start of the VM
# Unattended grants (docs/unattended-grants.md): one relaxed boot, then back to what was there before:
#   wsmg sip --relax [--value 0x67] [--reboot]
#   wsmg sip --restore [--reboot]
#   add --dry-run to print the changes only; --config <config.plist> edits that file (tests)
#
# How OpenCore applies it: NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > csr-active-config
# (4 bytes, little endian) is written at every boot, and listing the name under NVRAM > Delete for
# the same GUID makes OpenCore replace a value already stored in the firmware's NVRAM
# (OVMF_VARS.fd), so it also holds on a cold start. The change takes effect at the next boot (a full stop
# and start of the VM, or a restart from inside macOS: both go through OpenCore); macOS reads it as its
# SIP state.
#
# csr-active-config bits (xnu bsd/sys/csr.h):
#   0x001 UNTRUSTED_KEXTS   0x002 UNRESTRICTED_FS   0x004 TASK_FOR_PID     0x008 KERNEL_DEBUGGER
#   0x010 APPLE_INTERNAL    0x020 UNRESTRICTED_DTRACE 0x040 UNRESTRICTED_NVRAM 0x080 DEVICE_CONFIGURATION
#   0x100 ANY_RECOVERY_OS   0x200 UNAPPROVED_KEXTS  0x400 EXECUTABLE_POLICY_OVERRIDE 0x800 UNAUTHENTICATED_ROOT
# "Off" is 0x67 (0x1|0x2|0x4|0x20|0x40): what `csrutil disable` set before Big Sur. 0x2 (UNRESTRICTED_FS) is
# the bit SIP's file and launchd-job protection ("Operation not permitted while System Integrity Protection is
# engaged", launchctl error 150) and TCC.db's protection hang on; 0x4 and 0x20 let task_for_pid, debuggers and
# dtrace reach Apple's processes; 0x40 lets nvram write protected variables; 0x1 lets unsigned kexts load.
# Not set: 0x10 (Apple-internal behaviour), 0x8, 0x80/0x100 (enforced anyway), 0x200/0x400, and 0x800: the
# sealed system volume stays sealed and authenticated, so macOS updates keep working. --value overrides it.
# Exit codes: 0 ok, 2 usage, 3 not root, 8 no OpenCore config found, 9 edit failed (restored).
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
[ -n "${WSM_SIP_TEST_PATH:-}" ] && PATH="$WSM_SIP_TEST_PATH:$PATH"
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82
KEY=csr-active-config
STATE_DIR=${WSM_SIP_STATE_DIR:-/Library/WSM/grants}
BACKUP_DIR=${WSM_SIP_BACKUP_DIR:-/Library/WSM/sip-backups}   # config.plist before each edit (the last 5)
RETRY_SLEEP=${WSM_SIP_RETRY_SLEEP:-2}
OFF_VALUE=0x67 OFF_NUM=103   # 0x67
MODE=--status VALUE=$OFF_VALUE DRY=0 REBOOT=0 CONFIG="" JSON=0
while [ $# -gt 0 ]; do
    case "$1" in
        --status|--relax|--restore|--on|--off) MODE=$1; shift ;;
        status|on|off) MODE=--$1; shift ;;
        --json) JSON=1; shift ;;
        --value) VALUE=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        --reboot) REBOOT=1; shift ;;
        --config) CONFIG=$2; shift 2 ;;
        *) echo "wsm-sip: unknown argument $1 (usage: status [--json] | off [--value 0x67] | on | --relax | --restore)" >&2; exit 2 ;;
    esac
done
log() { [ "$JSON" = 1 ] || echo "wsm-sip: $*"; }
die() {
    code=$1; shift
    [ "$JSON" = 1 ] && printf '{"opencore":%s,"error":"%s"}\n' "$([ "$code" = 8 ] && echo false || echo true)" "$(echo "$*" | tr -d '\042\134')"
    echo "wsm-sip: $*" >&2; exit "$code"
}
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
[ -n "$CONFIG" ] || [ "$(id -u)" = 0 ] || [ "$MODE" = --status ] || die 3 "run as root (passwordless sudo)"

# 0x67 -> "ZwAAAA==" (4 bytes little endian, base64), validated.
to_b64() {
    v=$(printf '%d' "$1" 2>/dev/null) || die 2 "bad --value $1"
    if [ "$v" -lt 0 ] || [ "$v" -gt 4095 ]; then die 2 "--value must be 0x0..0xfff"; fi
    [ $((v & 0x800)) = 0 ] || die 2 "refusing 0x800 (unauthenticated root): WSM never needs it"
    # shellcheck disable=SC2059
    printf "$(printf '\\%03o\\%03o\\%03o\\%03o' $((v & 255)) $((v >> 8 & 255)) 0 0)" | base64 | tr -d '\n'
}

MOUNTED=""
# Spotlight (mdsync) can hold the volume for a moment: the change is written, so a busy unmount is retried.
cleanup() {
    [ -n "$MOUNTED" ] || return 0
    for t in 1 2 3 4 5; do
        diskutil unmount "$MOUNTED" >/dev/null 2>&1 && break
        [ $t = 5 ] && echo "wsm-sip: note: $MOUNTED is still mounted (busy); the change is saved" >&2
        sleep "$RETRY_SLEEP"
    done
    MOUNTED=""
    return 0
}
trap cleanup EXIT

# The OpenCore ESP: an EFI partition holding EFI/OC/config.plist. WSM's disk is labelled OPENCORE, so that one
# is tried first; a mount that fails (the disk is still settling after boot) is retried.
mount_point() { diskutil info "$1" 2>/dev/null | sed -n 's/^ *Mount Point: *//p'; }
find_config() {
    if [ -n "$CONFIG" ]; then [ ! -f "$CONFIG" ] || echo "$CONFIG"; return 0; fi
    list=$(diskutil list 2>/dev/null) || list=""
    devs="$(echo "$list" | awk '/OPENCORE/ && /disk[0-9]+s[0-9]+$/ {print $NF}') $(echo "$list" | awk '/EFI/ && /disk[0-9]+s[0-9]+$/ {print $NF}')"
    for dev in $devs; do
        mp=$(mount_point "$dev")
        if [ -z "$mp" ]; then
            for t in 1 2 3; do
                diskutil mount "$dev" >/dev/null 2>&1 && break
                [ $t = 3 ] || sleep "$RETRY_SLEEP"
            done
            mp=$(mount_point "$dev")
            [ -n "$mp" ] || continue
            if [ -f "$mp/EFI/OC/config.plist" ]; then MOUNTED=$dev; echo "$mp/EFI/OC/config.plist"; return; fi
            diskutil unmount "$dev" >/dev/null 2>&1 || true
        elif [ -f "$mp/EFI/OC/config.plist" ]; then echo "$mp/EFI/OC/config.plist"; return; fi
    done
}

current() {   # base64 of the configured value, or empty
    plutil -extract "NVRAM.Add.$GUID.$KEY" raw -o - "$1" 2>/dev/null || true
}

# A copy of config.plist before each edit, kept on the Mac (not on the small ESP): the last 5.
backup() {
    mkdir -p "$BACKUP_DIR" 2>/dev/null || return 0
    cp -p "$1" "$BACKUP_DIR/config.plist.$(date +%Y%m%d-%H%M%S).$$" 2>/dev/null || return 0
    # shellcheck disable=SC2012  # names are ours: config.plist.<stamp>.<pid>, no spaces
    ls -1t "$BACKUP_DIR"/config.plist.* 2>/dev/null | tail -n +6 | while read -r old; do rm -f "$old"; done
}

set_value() {   # <config> <base64>
    cfg=$1 b64=$2
    if [ "$DRY" = 1 ]; then echo "would set NVRAM.Add.$GUID.$KEY = $b64 and list it in NVRAM.Delete.$GUID in $cfg"; return 0; fi
    backup "$cfg"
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

# base64 of 4 little-endian bytes -> the number ("" for anything else)
b64_to_num() {
    [ -n "$1" ] || return 0
    # shellcheck disable=SC2046  # four numbers, split on purpose
    set -- $(printf '%s' "$1" | base64 --decode 2>/dev/null | od -An -tu1)
    [ $# -ge 1 ] || return 0
    echo $(( ${1:-0} + ${2:-0} * 256 + ${3:-0} * 65536 + ${4:-0} * 16777216 ))
}
classify() {   # <number> -> on | off | custom
    if [ "$1" = 0 ]; then echo on
    elif [ $(($1 & OFF_NUM)) = "$OFF_NUM" ]; then echo off
    else echo custom; fi
}
# The value this boot runs with: csr-active-config in NVRAM (absent = 0, SIP fully on).
running_num() {
    x=$(nvram -x "$GUID:$KEY" 2>/dev/null | tr -d ' \t\n') || x=""
    case "$x" in
        *"<data>"*) b64_to_num "$(echo "$x" | sed 's/.*<data>\([^<]*\)<\/data>.*/\1/')"; return ;;
    esac
    # Plain form: "<name><TAB>g%00%00%00" (printable bytes as themselves, the rest as %XX)
    v=$(nvram "$GUID:$KEY" 2>/dev/null | cut -f 2-) || v=""
    [ -n "$v" ] || { echo 0; return; }
    esc=$(printf '%s' "$v" | awk 'function hx(c) { return index("0123456789abcdef", tolower(c)) - 1 }
        { for (i = 1; i <= length($0); i++) { c = substr($0, i, 1)
              if (c == "%") { printf "\\0%o", hx(substr($0, i + 1, 1)) * 16 + hx(substr($0, i + 2, 1)); i += 2 }
              else printf "%s", c } }')
    # shellcheck disable=SC2046  # four numbers, split on purpose
    set -- $(printf '%b' "$esc" | od -An -tu1)
    echo $(( ${1:-0} + ${2:-0} * 256 + ${3:-0} * 65536 + ${4:-0} * 16777216 ))
}
hex8() { printf '0x%08x' "$1"; }

# The user's choice, kept by a later --restore of the grants route (which would otherwise put back the
# value from before its --relax).
remember_for_restore() {
    if [ -f "$STATE_DIR/csr-before-relax" ] && [ "$DRY" = 0 ]; then printf '%s\n' "$1" > "$STATE_DIR/csr-before-relax"; fi
}

cfg=$(find_config)
[ -n "$cfg" ] || die 8 "no OpenCore config.plist found (is this WSM's virtual machine?)"
log "OpenCore config: $cfg"
cur=$(current "$cfg")
case "$MODE" in
--status)
    cs=$(csrutil status 2>/dev/null | head -n 1 | tr -d '\042\134')
    rn=$(running_num); rn=${rn:-0}
    cn=$(b64_to_num "$cur")
    if [ -n "$cn" ]; then cc=$(classify "$cn"); cv=$(hex8 "$cn"); restart=$([ "$cn" = "$rn" ] && echo false || echo true)
    else cc=$(classify "$rn"); cv="unset"; restart=false; fi   # not set by OpenCore: NVRAM keeps what it has
    if [ "$JSON" = 1 ]; then
        printf '{"opencore":true,"configured":"%s","configured_value":"%s","running":"%s","running_value":"%s","restart_needed":%s,"csrutil":"%s"}\n' \
            "$cc" "$cv" "$(classify "$rn")" "$(hex8 "$rn")" "$restart" "$cs"
    else
        log "configured csr-active-config: ${cur:-not set}${cn:+ = $cv: SIP $cc from the next start}"
        log "this boot: $(hex8 "$rn"): SIP $(classify "$rn")"
        log "running system: ${cs:-csrutil not available}"
        [ "$restart" = true ] && log "restart needed: fully shut down macOS and start it again"
    fi
    ;;
--off|--on)
    if [ "$MODE" = --on ]; then new=AAAAAA==; VALUE=0x0; else new=$(to_b64 "$VALUE"); fi
    remember_for_restore "$new"
    what="SIP $(classify "$(b64_to_num "$new")")"
    if [ "$cur" = "$new" ]; then log "already set to $VALUE ($what from the next start)"
    else set_value "$cfg" "$new"; log "csr-active-config = $VALUE: $what from the next start of the VM (fully shut down macOS and start it again)"; fi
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
cleanup
if [ "$REBOOT" = 1 ] && [ "$MODE" != --status ]; then run shutdown -r now; fi
