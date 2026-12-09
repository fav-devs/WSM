#!/bin/sh
# wsm-sip.sh on a copy of an OpenCore-style config.plist (mocked plutil). No disk, no NVRAM.
#   sh test-sip.sh <repo root> <tmp dir>
set -eu
R=$1
T=$2/sip-test
rm -rf "$T"; mkdir -p "$T"
S="$R/src/wsm-guest-agent/grants/wsm-sip.sh"
export WSM_SIP_TEST_PATH="$R/tests/guest/mock" WSM_SIP_STATE_DIR="$T/state"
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
exit $fail
