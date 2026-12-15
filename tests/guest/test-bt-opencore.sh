#!/bin/sh
# src/wsm-guest/agent/wsm-bt-opencore.sh (wsmg bluetooth status|nvram|install|remove) on a copy of an OpenCore-style config.plist, with mocked PlistBuddy, plutil,
# diskutil, nvram and inject-kext.sh. No disk, no NVRAM, no root.
#   sh test-bt-opencore.sh <repo root> <tmp dir>
# shellcheck disable=SC2016  # sh -c bodies take their values as "$1" on purpose
set -eu
R=$1
T=$2/oc-bt-test
rm -rf "$T"
mkdir -p "$T/efi/EFI/OC" "$T/kexts" "$T/old" "$T/nolilu"
S="$R/src/wsm-guest/agent/wsm-bt-opencore.sh"
M="$R/tests/guest/mock-oc"
export WSM_OC_BT_TEST_PATH="$M:$R/tests/guest/mock" WSM_PLISTBUDDY="$M/PlistBuddy" INJECT_KEXT="$M/inject-kext.sh"
export MOCK_EFI_MOUNT="$T/efi" MOCK_NVRAM="$T/nvram"
# the IORegistry of a VM with the dongle on xHCI port 10 (wsm-bt-usbmap.sh), and the model the map is for
export WSM_BT_IOREG_FILE="$R/tests/guest/fixtures/ioreg-wsm-bt.txt" WSM_BT_MODEL=iMac20,1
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
kext "$T/kexts" BlueToolFixup 2.7.2
kext "$T/kexts" Lilu 1.7.1
kext "$T/old" BlueToolFixup 2.6.9
kext "$T/nolilu" BlueToolFixup 2.7.2

# an OpenCore image that already has Lilu (reims-ctl's may): only BlueToolFixup is added, after it
config with-lilu
cp "$C" "$T/pristine.plist"
refuse "BlueToolFixup older than 2.7.2 refused" bash "$S" install "$T/old"
expect "refusal changed nothing" cmp -s "$C" "$T/pristine.plist"
expect "install" bash "$S" install "$T/kexts"
expect "Kernel > Add: Lilu, WhateverGreen, BlueToolFixup, WsmUSBMap" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext', 'BlueToolFixup.kext', 'WsmUSBMap.kext']" ]
M="$T/efi/EFI/OC/Kexts/WsmUSBMap.kext/Contents/Info.plist"
um() { python3 -I -c "
import plistlib, sys
p = plistlib.load(open(sys.argv[1], 'rb'))['IOKitPersonalities']['WSM-XHC']
print(eval(sys.argv[2], {'p': p, 'm': p['IOProviderMergeProperties']}))" "$M" "$1"; }
expect "USB map: the dongle's port 10 internal, both key sets" [ "$(um "[m['ports']['HS10'][k] for k in ('UsbConnector', 'usb-port-type')] + [m['ports']['HS10']['port'].hex()]")" = "[255, 255, '0a000000']" ]
expect "USB map: every port of the controller kept, as it was" [ "$(um "sorted((k, v['UsbConnector']) for k, v in m['ports'].items())")" = "[('HS09', 0), ('HS10', 255), ('HS11', 0), ('HS12', 0), ('SS01', 3), ('SS02', 9), ('SS03', 3), ('SS04', 3)]" ]
expect "USB map: matches the controller, for this model" [ "$(um "(p['IOClass'], p['IONameMatch'], p['IOProviderClass'], p['model'], m['port-count'].hex())")" = "('AppleUSBHostMergeProperties', 'XHC', 'AppleUSBXHCIPCI', 'iMac20,1', '0c000000')" ]
expect "the existing Lilu untouched" [ "$(q "c['Kernel']['Add'][0]['Comment']")" = "" ]
expect "bluetoothExternalDongleFailed = 00" [ "$(q "c['NVRAM']['Add'][G]['bluetoothExternalDongleFailed'].hex()")" = 00 ]
expect "bluetoothInternalControllerInfo = 14 zero bytes" [ "$(q "c['NVRAM']['Add'][G]['bluetoothInternalControllerInfo'].hex()")" = 0000000000000000000000000000 ]
expect "both keys under Delete, boot-args kept there" [ "$(q "sorted(c['NVRAM']['Delete'][G])")" = "['bluetoothExternalDongleFailed', 'bluetoothInternalControllerInfo', 'boot-args']" ]
expect "boot-args unchanged" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = keepsyms=1 ]
expect "csr-active-config kept" [ "$(q "c['NVRAM']['Add'][G]['csr-active-config'].hex()")" = 00000000 ]
expect "install again" bash "$S" install "$T/kexts"
expect "idempotent: one BlueToolFixup and one map, no duplicate Delete entries" [ "$(q "(len(c['Kernel']['Add']), len(c['NVRAM']['Delete'][G]))")" = "(4, 3)" ]
expect "install --boardid" bash "$S" install "$T/kexts" --boardid
expect "boot-args gets -btlfxboardid" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = "keepsyms=1 -btlfxboardid" ]
expect "install --boardid again" bash "$S" install "$T/kexts" --boardid
expect "-btlfxboardid not doubled" [ "$(q "c['NVRAM']['Add'][G]['boot-args']")" = "keepsyms=1 -btlfxboardid" ]
expect "status" bash "$S" status
expect "remove" bash "$S" remove
expect "BlueToolFixup and the USB map gone, the Lilu that was there kept" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext']" ]
expect "the map's files gone" [ ! -e "$T/efi/EFI/OC/Kexts/WsmUSBMap.kext" ]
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
expect "Lilu before BlueToolFixup" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['WhateverGreen.kext', 'Lilu.kext', 'BlueToolFixup.kext', 'WsmUSBMap.kext']" ]
expect "remove" bash "$S" remove
expect "WSM's Lilu removed too" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['WhateverGreen.kext']" ]

# the NVRAM-only experiment
expect "nvram" bash "$S" nvram
expect "both keys set now" [ "$(grep -c "^$G:bluetooth" "$MOCK_NVRAM")" = 2 ]
expect "internal controller info: 14 zero bytes" grep -q "^$G:bluetoothInternalControllerInfo	\(%00\)\{14\}$" "$MOCK_NVRAM"
expect "remove clears them" bash "$S" remove
expect "none left" [ "$(grep -c "^$G:bluetooth" "$MOCK_NVRAM" || true)" = 0 ]
refuse "unknown command refused" bash "$S" frobnicate

# usbmap on its own, and with no dongle attached
config with-lilu
expect "usbmap" bash "$S" usbmap
expect "usbmap: only the map added" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext', 'WsmUSBMap.kext']" ]
expect "usbmap again: not twice" sh -c 'bash "$1" usbmap >/dev/null && [ "$(grep -c WsmUSBMap.kext "$2")" = 1 ]' _ "$S" "$C"
grep -v BCM20702A0 "$WSM_BT_IOREG_FILE" | sed 's/"idVendor" = 2652/"idVendor" = 1/' > "$T/ioreg-no-dongle.txt"
config with-lilu
refuse "usbmap with no dongle refused" env WSM_BT_IOREG_FILE="$T/ioreg-no-dongle.txt" bash "$S" usbmap
expect "nothing added" [ "$(q "len(c['Kernel']['Add'])")" = 2 ]
out=$(WSM_BT_IOREG_FILE="$T/ioreg-no-dongle.txt" bash "$S" install "$T/kexts" 2>&1)
expect "install with no dongle: the rest goes in, and it says so" sh -c 'printf "%s" "$1" | grep -q "no USB map: the dongle is not attached"' _ "$out"
expect "install with no dongle: no map" [ "$(q "[k['BundlePath'] for k in c['Kernel']['Add']]")" = "['Lilu.kext', 'WhateverGreen.kext', 'BlueToolFixup.kext']" ]
expect "status names the dongle's port" sh -c 'bash "$1" status | grep -q "wsm-bt dongle: BCM20702A0 on port 10, not internal"' _ "$S"
# bluetoothd (macOS 12+) looks for the internal controller by name: the port list says whether the dongle has it
expect "ports: the chip's name is not what bluetoothd looks for" sh -c 'bash "$1" list | grep -q "wsm-bt dongle name: BCM20702A0: bluetoothd looks for"' _ "$R/src/wsm-guest/agent/wsm-bt-usbmap.sh"
# bluetoothd skips a device whose bDeviceClass is not E0/EF/FF (wsm-bt's composite layout has 0)
expect "ports: class E0 is taken" sh -c 'bash "$1" list | grep -q "wsm-bt dongle class: 224: one bluetoothd takes"' _ "$R/src/wsm-guest/agent/wsm-bt-usbmap.sh"
sed 's/"bDeviceClass" = 224/"bDeviceClass" = 0/' "$WSM_BT_IOREG_FILE" > "$T/ioreg-class0.txt"
expect "ports: class 0 (composite) is skipped" sh -c 'WSM_BT_IOREG_FILE=$2 bash "$1" list | grep -q "wsm-bt dongle class: 0: bluetoothd skips it"' _ "$R/src/wsm-guest/agent/wsm-bt-usbmap.sh" "$T/ioreg-class0.txt"
sed 's/BCM20702A0@/Bluetooth USB Host Controller@/' "$WSM_BT_IOREG_FILE" > "$T/ioreg-named.txt"
expect "ports: Bluetooth USB Host Controller is" sh -c 'WSM_BT_IOREG_FILE=$2 bash "$1" list | grep -q "wsm-bt dongle name: Bluetooth USB Host Controller: what bluetoothd looks for"' _ "$R/src/wsm-guest/agent/wsm-bt-usbmap.sh" "$T/ioreg-named.txt"

if [ $fail != 0 ]; then echo "test-bt-opencore: FAILED"; exit 1; fi
echo "test-bt-opencore: all passed"
