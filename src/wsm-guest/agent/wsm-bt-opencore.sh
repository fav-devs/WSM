#!/bin/bash
# wsm-bt-opencore.sh - what macOS 12+ needs beside WSM's virtual Bluetooth dongle (wsm-bt) to accept a non-Apple
# controller: Lilu + BlueToolFixup in OpenCore, and the two Bluetooth NVRAM keys BrcmPatchRAM 2.7.0+ requires on every
# macOS version (docs/virtual-devices.md, "Bluetooth: when macOS does not take the dongle"). Runs inside the Mac, as
# root, through wsmg (which does the sudo -n and finds the payload's bin/); the dev or test VM only, until it has been
# proven there.
#
#   wsmg bluetooth nvram                  the NVRAM keys only, set now (no kext, no OpenCore change): the cheapest
#                                         first experiment; restart afterwards
#   wsmg bluetooth install [DIR] [--boardid]
#                                         DIR (default: the payload's bin/) holds BlueToolFixup.kext (2.7.2+, the first
#                                         with macOS 26 patches) and Lilu.kext (1.5.4+), the versions pinned in
#                                         packaging/qemu/wsm-bt/oc-kexts.lock. Lilu is added only if OpenCore has none.
#                                         The NVRAM keys go into OpenCore's config (set at every boot). --boardid adds
#                                         -btlfxboardid (the board-id patch, off by default on macOS 14+) to boot-args.
#                                         Also the USB map below, when the dongle is attached.
#   wsmg bluetooth usbmap                 a codeless WsmUSBMap.kext that makes the dongle's port internal (255), which
#                                         macOS 12+'s bluetoothd requires (wsm-bt-usbmap.sh); rerun it if the port moves
#   wsmg bluetooth remove                 undoes install, usbmap and nvram (a Lilu that was there before stays)
#   wsmg bluetooth status
#
# Kexts are added with inject-kext.sh (the same OpenCore Kernel > Add route as WsmBus.kext); its entries carry the
# comment com.wsm.dev, which is how remove knows a Lilu is WSM's. config.plist is backed up before every change.
set -eu
# tests (tests/guest/test-bt-opencore.sh): mocked macOS tools first in PATH
[ -n "${WSM_OC_BT_TEST_PATH:-}" ] && PATH="$WSM_OC_BT_TEST_PATH:$PATH"
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82
KEYS="bluetoothExternalDongleFailed bluetoothInternalControllerInfo"
PB=${WSM_PLISTBUDDY:-/usr/libexec/PlistBuddy}
HERE=$(cd "$(dirname "$0")" && pwd)
INJECT=${INJECT_KEXT:-}
for c in "$HERE/../../../packaging/qemu/virtio-fs-wsm/inject-kext.sh" "$HERE/inject-kext.sh"; do   # payload or checkout layout
    [ -z "$INJECT" ] && [ -f "$c" ] && INJECT=$c
done

USBMAP=$HERE/wsm-bt-usbmap.sh
die() { echo "wsm-bt-opencore: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || die "run as root (sudo)"

# value "<key>": the base64 of a key's NVRAM value: bluetoothExternalDongleFailed = 00 (the dongle did not fail),
# bluetoothInternalControllerInfo = 14 zero bytes (no internal controller to look for)
value() { if [ "$1" = bluetoothExternalDongleFailed ]; then echo "AA=="; else echo "AAAAAAAAAAAAAAAAAAA="; fi; }
hex() { if [ "$1" = bluetoothExternalDongleFailed ]; then echo "%00"; else printf '%%00%.0s' 1 2 3 4 5 6 7 8 9 10 11 12 13 14; fi; }

# version_ge a b: a >= b for dotted versions
version_ge() {
    local IFS=.
    # shellcheck disable=SC2206 # split on dots on purpose
    local a=($1) b=($2) i
    for i in 0 1 2; do
        [ "${a[$i]:-0}" -gt "${b[$i]:-0}" ] && return 0
        [ "${a[$i]:-0}" -lt "${b[$i]:-0}" ] && return 1
    done
    return 0
}
kext_version() { $PB -c "Print :CFBundleShortVersionString" "$1/Contents/Info.plist" 2>/dev/null || echo 0; }

EFI=""
MOUNTED=""
P=""
mount_oc() {
    EFI=$(diskutil list | awk '/OPENCORE/ {print $NF}' | head -n 1)
    [ -n "$EFI" ] || die "OpenCore EFI partition not found"
    if ! diskutil info "$EFI" | grep -q 'Mounted: *Yes'; then diskutil mount "$EFI" >/dev/null && MOUNTED=1; fi
    P="$(diskutil info "$EFI" | awk -F': *' '/Mount Point/ {print $2}')/EFI/OC/config.plist"
    [ -f "$P" ] || die "no OpenCore config.plist at $P"
}
umount_oc() { sync; if [ -n "$MOUNTED" ]; then diskutil unmount "$EFI" >/dev/null || true; fi; }
backup() { cp "$P" "$P.bak-$(date +%s)"; }

# index of a Kernel > Add entry by bundle name, or nothing
kext_index() {
    local i=0
    while $PB -c "Print :Kernel:Add:$i:BundlePath" "$P" >/dev/null 2>&1; do
        [ "$($PB -c "Print :Kernel:Add:$i:BundlePath" "$P")" = "$1" ] && { echo "$i"; return; }
        i=$((i + 1))
    done
}
in_delete() { $PB -c "Print :NVRAM:Delete:$GUID" "$P" 2>/dev/null | grep -q -x " *$1"; }
boot_args() { $PB -c "Print :NVRAM:Add:$GUID:boot-args" "$P" 2>/dev/null || true; }

set_oc_nvram() {
    local k
    $PB -c "Print :NVRAM:Add:$GUID" "$P" >/dev/null 2>&1 || $PB -c "Add :NVRAM:Add:$GUID dict" "$P"
    $PB -c "Print :NVRAM:Delete:$GUID" "$P" >/dev/null 2>&1 || $PB -c "Add :NVRAM:Delete:$GUID array" "$P"
    for k in $KEYS; do
        plutil -replace "NVRAM.Add.$GUID.$k" -data "$(value "$k")" "$P"
        in_delete "$k" || $PB -c "Add :NVRAM:Delete:$GUID:0 string $k" "$P"   # so OpenCore writes it at every boot
    done
}
clear_oc_nvram() {
    local k i
    for k in $KEYS; do
        $PB -c "Delete :NVRAM:Add:$GUID:$k" "$P" 2>/dev/null || true
        i=0
        while $PB -c "Print :NVRAM:Delete:$GUID:$i" "$P" >/dev/null 2>&1; do
            if [ "$($PB -c "Print :NVRAM:Delete:$GUID:$i" "$P")" = "$k" ]; then $PB -c "Delete :NVRAM:Delete:$GUID:$i" "$P"; else i=$((i + 1)); fi
        done
    done
}
set_boot_arg() {   # set_boot_arg <arg> on|off
    local cur new
    cur=$(boot_args)
    new=$(echo " $cur " | sed "s/ $1 / /g; s/^ *//; s/ *$//")
    [ "$2" = on ] && new=$(echo "$new $1" | sed 's/^ *//')
    [ "$new" = "$cur" ] && return
    $PB -c "Set :NVRAM:Add:$GUID:boot-args $new" "$P" 2>/dev/null || $PB -c "Add :NVRAM:Add:$GUID:boot-args string $new" "$P"
}

# The USB map kext for the port the dongle is on, injected like the others. 0 done, 3 no dongle attached.
inject_usbmap() {
    local t rc
    t=$(mktemp -d "${TMPDIR:-/tmp}/wsm-usbmap.XXXXXX")
    mkdir -p "$t/WsmUSBMap.kext/Contents"
    bash "$USBMAP" plist "$t/WsmUSBMap.kext/Contents/Info.plist"
    rc=$?
    if [ $rc = 0 ]; then bash "$INJECT" "$t/WsmUSBMap.kext"; rc=$?; fi
    rm -rf "$t"
    return $rc
}

cmd=${1:-status}
case "$cmd" in
nvram)
    for k in $KEYS; do nvram "$GUID:$k=$(hex "$k")"; done
    nvram -p | grep -i bluetooth
    echo "done: Bluetooth NVRAM keys set (restart macOS; undo with: wsmg bluetooth remove)"
    ;;
install)
    dir=${2:-}
    if [ -z "$dir" ] || [ ! -d "$dir/BlueToolFixup.kext" ]; then die "usage: install <dir with BlueToolFixup.kext [and Lilu.kext]> [--boardid]"; fi
    [ -n "$INJECT" ] || die "inject-kext.sh not found (set INJECT_KEXT)"
    v=$(kext_version "$dir/BlueToolFixup.kext")
    version_ge "$v" 2.7.2 || die "BlueToolFixup $v is too old: 2.7.2 is the first with the macOS 26 bluetoothd patches"
    mount_oc
    backup
    if [ -z "$(kext_index Lilu.kext)" ]; then
        [ -d "$dir/Lilu.kext" ] || die "OpenCore has no Lilu.kext and $dir has none either"
        lv=$(kext_version "$dir/Lilu.kext")
        version_ge "$lv" 1.5.4 || die "Lilu $lv is too old (BlueToolFixup needs 1.5.4+)"
        umount_oc
        bash "$INJECT" "$dir/Lilu.kext"
        mount_oc
    else
        echo "Lilu.kext: already in OpenCore (kept as it is)"
    fi
    umount_oc
    bash "$INJECT" "$dir/BlueToolFixup.kext"   # appended: after Lilu, as OpenCore needs
    mount_oc
    set_oc_nvram
    if [ "${3:-}" = --boardid ]; then set_boot_arg -btlfxboardid on; fi
    echo "boot-args: $(boot_args)"
    umount_oc
    if inject_usbmap; then usb="and the USB map"; else usb="(no USB map: the dongle is not attached; run wsmg bluetooth usbmap once it is)"; fi
    echo "done: Lilu + BlueToolFixup $v, the Bluetooth NVRAM keys $usb are in OpenCore (restart the VM)"
    ;;
usbmap)
    [ -n "$INJECT" ] || die "inject-kext.sh not found (set INJECT_KEXT)"
    inject_usbmap || die "no USB map written (see above)"
    echo "done: the dongle's port is internal from the next boot (restart the VM)"
    ;;
remove)
    [ -n "$INJECT" ] || die "inject-kext.sh not found (set INJECT_KEXT)"
    mount_oc
    backup
    i=$(kext_index BlueToolFixup.kext)
    map=$(kext_index WsmUSBMap.kext)
    lilu=$(kext_index Lilu.kext)
    wsm_lilu=""
    [ -n "$lilu" ] && [ "$($PB -c "Print :Kernel:Add:$lilu:Comment" "$P" 2>/dev/null)" = com.wsm.dev ] && wsm_lilu=1
    clear_oc_nvram
    set_boot_arg -btlfxboardid off
    umount_oc
    if [ -n "$i" ]; then bash "$INJECT" /BlueToolFixup.kext remove; fi
    if [ -n "$map" ]; then bash "$INJECT" /WsmUSBMap.kext remove; fi
    if [ -n "$wsm_lilu" ]; then bash "$INJECT" /Lilu.kext remove; fi
    for k in $KEYS; do nvram -d "$GUID:$k" 2>/dev/null || true; done
    echo "done: removed (reboot the VM)"
    ;;
status)
    mount_oc
    lilu=$(kext_index Lilu.kext)
    btlfx=$(kext_index BlueToolFixup.kext)
    map=$(kext_index WsmUSBMap.kext)
    echo "Kernel > Add: Lilu ${lilu:+at index }${lilu:-missing}, BlueToolFixup ${btlfx:+at index }${btlfx:-missing}, WsmUSBMap ${map:+at index }${map:-missing}"
    for k in $KEYS; do
        echo "OpenCore NVRAM $k: $($PB -c "Print :NVRAM:Add:$GUID:$k" "$P" 2>/dev/null | od -An -tx1 | tr -d ' \n' | sed 's/0a$//' || true)$(in_delete "$k" && echo ' (in Delete)')"
    done
    echo "boot-args: $(boot_args)"
    umount_oc
    nvram -p | grep -i -E 'bluetooth|boot-args' || true
    kmutil showloaded --list-only 2>/dev/null | grep -i -E 'lilu|bluetoolfixup' || echo "loaded: neither Lilu nor BlueToolFixup"
    bash "$USBMAP" list | tail -n 1
    ;;
*) die "usage: nvram | install <dir> [--boardid] | usbmap | remove | status" ;;
esac
