#!/bin/sh
# wsm-sip.sh on a copy of an OpenCore-style config.plist (mocked plutil). No disk, no NVRAM.
#   sh test-sip.sh <repo root> <tmp dir>
set -eu
R=$1
T=$2/sip-test
rm -rf "$T"; mkdir -p "$T"
S="$R/src/wsm-guest-agent/grants/wsm-sip.sh"
export WSM_SIP_TEST_PATH="$R/tests/guest/mock" WSM_SIP_STATE_DIR="$T/state" WSM_SIP_BACKUP_DIR="$T/backups" WSM_SIP_RETRY_SLEEP=0
unset MOCK_NVRAM_CSR MOCK_NVRAM_PLAIN
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
get() { "$R/tests/guest/mock/plutil" -extract "$1" raw -o - "$T/config.plist" 2>/dev/null || echo missing; }
G=7C436110-AB2A-4BBB-A880-FE41995C9F82

python3 -I - "$T/config.plist" <<'PY'
import plistlib, sys
cfg = {"Misc": {"Security": {"SecureBootModel": "Disabled"}},
       "NVRAM": {"Add": {"7C436110-AB2A-4BBB-A880-FE41995C9F82": {"boot-args": "keepsyms=1", "csr-active-config": b"\0\0\0\0"}},
                 "Delete": {"7C436110-AB2A-4BBB-A880-FE41995C9F82": ["boot-args"]}, "WriteFlash": True}}
plistlib.dump(cfg, open(sys.argv[1], "wb"))
PY
cp "$T/config.plist" "$T/pristine.plist"

expect "status" sh "$S" --status --config "$T/config.plist"
expect "relax dry run" sh "$S" --relax --dry-run --config "$T/config.plist"
expect "dry run changed nothing" cmp -s "$T/config.plist" "$T/pristine.plist"
expect "relax 0x67" sh "$S" --relax --config "$T/config.plist"
expect "value is 67 00 00 00" [ "$(get "NVRAM.Add.$G.csr-active-config")" = ZwAAAA== ]
expect "listed under Delete" [ "$(get "NVRAM.Delete.$G.1")" = csr-active-config ]
expect "other keys kept" [ "$(get "NVRAM.Add.$G.boot-args")" = keepsyms=1 ]
expect "relax is idempotent" sh "$S" --relax --config "$T/config.plist"
expect "Delete not duplicated" [ "$(get "NVRAM.Delete.$G.2")" = missing ]
expect "restore" sh "$S" --restore --config "$T/config.plist"
expect "back to 00000000" [ "$(get "NVRAM.Add.$G.csr-active-config")" = AAAAAA== ]
refuse "0x800 refused" sh "$S" --relax --value 0x800 --config "$T/config.plist"
refuse "garbage value refused" sh "$S" --relax --value lots --config "$T/config.plist"
expect "custom value 0x2" sh "$S" --relax --value 0x2 --config "$T/config.plist"
expect "value is 02 00 00 00" [ "$(get "NVRAM.Add.$G.csr-active-config")" = AgAAAA== ]
sh "$S" --restore --config "$T/config.plist" >/dev/null
# A config without the GUID dictionaries gets them created.
python3 -I -c 'import plistlib,sys; plistlib.dump({"NVRAM": {"Add": {}, "Delete": {}}}, open(sys.argv[1], "wb"))' "$T/config.plist"
rm -rf "$T/state"
expect "relax on a bare config" sh "$S" --relax --config "$T/config.plist"
expect "value created" [ "$(get "NVRAM.Add.$G.csr-active-config")" = ZwAAAA== ]
expect "Delete created" [ "$(get "NVRAM.Delete.$G.0")" = csr-active-config ]
expect "restore with no prior value" sh "$S" --restore --config "$T/config.plist"
expect "SIP fully on after restore" [ "$(get "NVRAM.Add.$G.csr-active-config")" = AAAAAA== ]
refuse "missing config refused" sh "$S" --relax --config "$T/nope.plist"
# The user's setting: wsmg sip status|off|on (docs/sip.md)
sip() { sh "$S" "$@" --config "$T/config.plist"; }
st() { sip status --json; }
nbak() { find "$T/backups" -type f | wc -l | tr -d ' '; }
# shellcheck disable=SC2317,SC2329  # called through expect
has() { case "$1" in *"$2"*) return 0 ;; esac; echo "  got: $1"; return 1; }
rm -rf "$T/state" "$T/backups"; cp "$T/pristine.plist" "$T/config.plist"
expect "status --json: on, no restart" has "$(st)" '"configured":"on","configured_value":"0x00000000","running":"on","running_value":"0x00000000","restart_needed":false'
expect "status --json is one line" [ "$(st | wc -l | tr -d ' ')" = 1 ]
expect "off" sip off
expect "off writes 0x67" [ "$(get "NVRAM.Add.$G.csr-active-config")" = ZwAAAA== ]
expect "off lists it under Delete (applies on cold boot)" [ "$(get "NVRAM.Delete.$G.1")" = csr-active-config ]
expect "off keeps a backup" [ "$(nbak)" = 1 ]
expect "off: restart needed while this boot runs with 0" has "$(st)" '"configured":"off","configured_value":"0x00000067","running":"on","running_value":"0x00000000","restart_needed":true'
expect "after the restart (XML nvram): off, nothing pending" has "$(MOCK_NVRAM_CSR=67000000 st)" '"running":"off","running_value":"0x00000067","restart_needed":false'
expect "after the restart (plain nvram): off" has "$(MOCK_NVRAM_CSR=67000000 MOCK_NVRAM_PLAIN=1 st)" '"running":"off","running_value":"0x00000067","restart_needed":false'
expect "csrutil text is passed on" has "$(MOCK_SIP=fsoff st)" '"csrutil":"System Integrity Protection status: unknown (Custom Configuration)."'
expect "off again is a no-op" has "$(sip off)" "already set"
expect "no second backup for a no-op" [ "$(nbak)" = 1 ]
expect "on" sip on
expect "on writes 0" [ "$(get "NVRAM.Add.$G.csr-active-config")" = AAAAAA== ]
expect "on: restart needed after an off boot" has "$(MOCK_NVRAM_CSR=67000000 st)" '"configured":"on","configured_value":"0x00000000","running":"off","running_value":"0x00000067","restart_needed":true'
expect "custom value classified" sip off --value 0x2
expect "0x2 is custom" has "$(st)" '"configured":"custom","configured_value":"0x00000002"'
refuse "off refuses 0x800" sip off --value 0x867
for _ in 1 2 3 4 5 6; do sip on >/dev/null; sip off >/dev/null; done
expect "backups capped at 5" [ "$(nbak)" = 5 ]
expect "dashed forms work too" sip --on
# The grants route keeps the user's choice: off during a relax/restore cycle stays off.
rm -rf "$T/state"; sip on >/dev/null
sip --relax --value 0x2 >/dev/null
expect "off while relaxed" sip off
sip --restore >/dev/null
expect "restore keeps the user's off" [ "$(get "NVRAM.Add.$G.csr-active-config")" = ZwAAAA== ]
# No OpenCore: exit 8, and --json says so
rc=0; out=$(sh "$S" status --json --config "$T/nope.plist" 2>/dev/null) || rc=$?
expect "no OpenCore: exit 8" [ "$rc" = 8 ]
expect "no OpenCore: JSON says opencore false" has "$out" '{"opencore":false,"error":"no OpenCore config.plist found'
rc=0; sh "$S" off --config "$T/nope.plist" 2>/dev/null || rc=$?
expect "off without OpenCore: exit 8" [ "$rc" = 8 ]
refuse "unknown verb refused" sip frob
exit $fail
