#!/bin/sh
# src/wsm-guest/agent/wsm-bt-opencore.sh (wsmg bluetooth status|nvram|install|remove) on a copy of an OpenCore-style config.plist, with mocked PlistBuddy, plutil,
# diskutil, nvram and inject-kext.sh. No disk, no NVRAM, no root.
#   sh test-bt-opencore.sh <repo root> <tmp dir>
set -eu
R=$1
T=$2/oc-bt-test
rm -rf "$T"
mkdir -p "$T/efi/EFI/OC" "$T/kexts" "$T/old" "$T/nolilu"
S="$R/src/wsm-guest/agent/wsm-bt-opencore.sh"
M="$R/tests/guest/mock-oc"
export WSM_OC_BT_TEST_PATH="$M:$R/tests/guest/mock" WSM_PLISTBUDDY="$M/PlistBuddy" INJECT_KEXT="$M/inject-kext.sh"
export MOCK_EFI_MOUNT="$T/efi" MOCK_NVRAM="$T/nvram"
C="$T/efi/EFI/OC/config.plist"
G=7C436110-AB2A-4BBB-A880-FE41995C9F82
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@" >/dev/null 2>&1; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
q() { python3 -I -c "
import plistlib, sys
c = plistlib.load(open(sys.argv[1], 'rb'))
print(eval(sys.argv[2], {'c': c, 'G': '$G'}))" "$C" "$1"; }

kext() {   # kext <dir> <name> <version>
    mkdir -p "$1/$2.kext/Contents"
    python3 -I -c "import plistlib, sys; plistlib.dump({'CFBundleShortVersionString': sys.argv[2]}, open(sys.argv[1], 'wb'))" \
        "$1/$2.kext/Contents/Info.plist" "$3"
}
config() {   # config with-lilu|no-lilu
    python3 -I - "$C" "$1" <<'PY'
import plistlib, sys
G = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
add = [{"BundlePath": "WhateverGreen.kext", "Comment": "", "Enabled": True}]
if sys.argv[2] == "with-lilu":
    add.insert(0, {"BundlePath": "Lilu.kext", "Comment": "", "Enabled": True})
cfg = {"Kernel": {"Add": add, "Quirks": {}},
       "NVRAM": {"Add": {G: {"boot-args": "keepsyms=1", "csr-active-config": b"\0\0\0\0"}},
                 "Delete": {G: ["boot-args"]}, "WriteFlash": True}}
plistlib.dump(cfg, open(sys.argv[1], "wb"))
PY
}
kext "$T/kexts" BlueToolFixup 2.7.3
kext "$T/kexts" Lilu 1.7.1
kext "$T/old" BlueToolFixup 2.6.9
kext "$T/nolilu" BlueToolFixup 2.7.3

# an OpenCore image that already has Lilu (reims-ctl's may): only BlueToolFixup is added, after it
config with-lilu
cp "$C" "$T/pristine.plist"
refuse "BlueToolFixup older than 2.7.2 refused" bash "$S" install "$T/old"
expect "refusal changed nothing" cmp -s "$C" "$T/pristine.plist"
expect "install" bash "$S" install "$T/kexts"
expect "Kernel > Add: Lilu, WhateverGreen, BlueToolFixup" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext', 'BlueToolFixup.kext']" ]
expect "the existing Lilu untouched" [ "$(q "c['Kernel']['Add'][0]['Comment']")" = "" ]
expect "bluetoothExternalDongleFailed = 00" [ "$(q "c['NVRAM']['Add'][G]['bluetoothExternalDongleFailed'].hex()")" = 00 ]
expect "bluetoothInternalControllerInfo = 14 zero bytes" [ "$(q "c['NVRAM']['Add'][G]['bluetoothInternalControllerInfo'].hex()")" = 0000000000000000000000000000 ]
expect "both keys under Delete, boot-args kept there" [ "$(q "sorted(c['NVRAM']['Delete'][G])")" = "['bluetoothExternalDongleFailed', 'bluetoothInternalControllerInfo', 'boot-args']" ]
expect "boot-args unchanged" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = keepsyms=1 ]
expect "csr-active-config kept" [ "$(q "c['NVRAM']['Add'][G]['csr-active-config'].hex()")" = 00000000 ]
expect "install again" bash "$S" install "$T/kexts"
expect "idempotent: one BlueToolFixup, no duplicate Delete entries" [ "$(q "(len(c['Kernel']['Add']), len(c['NVRAM']['Delete'][G]))")" = "(3, 3)" ]
expect "install --boardid" bash "$S" install "$T/kexts" --boardid
expect "boot-args gets -btlfxboardid" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = "keepsyms=1 -btlfxboardid" ]
expect "install --boardid again" bash "$S" install "$T/kexts" --boardid
expect "-btlfxboardid not doubled" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = "keepsyms=1 -btlfxboardid" ]
expect "status" bash "$S" status
expect "remove" bash "$S" remove
expect "BlueToolFixup gone, the Lilu that was there kept" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext']" ]
expect "NVRAM keys gone from Add" [ "$(q "sorted(c['NVRAM']['Add'][G])")" = "['boot-args', 'csr-active-config']" ]
expect "Delete back to boot-args" [ "$(q "c['NVRAM']['Delete'][G]")" = "['boot-args']" ]
expect "boot-args back" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = keepsyms=1 ]

# no Lilu in OpenCore: WSM's goes in first, and goes again on remove
config no-lilu
refuse "no Lilu anywhere refused" bash "$S" install "$T/nolilu"
kext "$T/oldlilu" Lilu 1.5.0
cp -R "$T/nolilu/BlueToolFixup.kext" "$T/oldlilu/"
refuse "Lilu older than 1.5.4 refused" bash "$S" install "$T/oldlilu"
expect "install with Lilu" bash "$S" install "$T/kexts"
expect "Lilu before BlueToolFixup" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['WhateverGreen.kext', 'Lilu.kext', 'BlueToolFixup.kext']" ]
expect "remove" bash "$S" remove
expect "WSM's Lilu removed too" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['WhateverGreen.kext']" ]

# the NVRAM-only experiment
expect "nvram" bash "$S" nvram
expect "both keys set now" [ "$(grep -c "^$G:bluetooth" "$MOCK_NVRAM")" = 2 ]
expect "internal controller info: 14 zero bytes" grep -q "^$G:bluetoothInternalControllerInfo	\(%00\)\{14\}$" "$MOCK_NVRAM"
expect "remove clears them" bash "$S" remove
expect "none left" [ "$(grep -c "^$G:bluetooth" "$MOCK_NVRAM" || true)" = 0 ]
refuse "unknown command refused" bash "$S" frobnicate

if [ $fail != 0 ]; then echo "test-bt-opencore: FAILED"; exit 1; fi
echo "test-bt-opencore: all passed"
