#!/bin/bash
# wsm-bt-diag.sh - collect what macOS did with WSM's virtual Bluetooth dongle (wsm-bt), for docs/virtual-devices.md
# ("Bluetooth: when macOS does not take the dongle"). Runs inside the Mac (the dev or test VM), as the admin user,
# through wsmg:
#
#     wsmg bluetooth diag [minutes]      (default: the last 15 minutes of logs)
#
# Read-only: it changes nothing. With passwordless sudo it also reads OpenCore's config.plist (Kernel > Add, the
# Bluetooth NVRAM keys, boot-args) from the EFI partition, mounting it read-only if needed and unmounting it again.
# Privacy: it never prints the Mac's serial number, MLB, ROM or UUIDs (only SystemProductName and board-id).
# Output: a folder and a .tgz in /tmp; send the .tgz back.
set -u
MIN=${1:-15}
case "$MIN" in '' | *[!0-9]*) echo "usage: bash bt-diag.sh [minutes]" >&2; exit 2 ;; esac
OUT=/tmp/wsm-bt-diag-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" || exit 1
SUDO=""
if sudo -n true 2>/dev/null; then SUDO="sudo -n"; fi
GUID=7C436110-AB2A-4BBB-A880-FE41995C9F82

# run <file> <title> <command...>: one section, stdout and stderr kept
run() {
    local f=$1 t=$2
    shift 2
    { echo "### $t"; echo "\$ $*"; "$@" 2>&1; echo "(exit $?)"; echo; } >> "$OUT/$f"
}

echo "collecting into $OUT ..."

# --- the machine
run system.txt "macOS" sw_vers
run system.txt "kernel" uname -a
run system.txt "SIP" csrutil status
run system.txt "model and board-id (SMBIOS: decides whether BlueTool expects a built-in UART radio)" \
    sh -c "sysctl -n hw.model; ioreg -p IODeviceTree -r -n / -d 1 | grep -E '\"(board-id|model|target-type)\"'"
run system.txt "boot-args" nvram boot-args
run system.txt "Bluetooth NVRAM (bluetoothExternalDongleFailed, bluetoothInternalControllerInfo, ...)" \
    sh -c "nvram -p | grep -i -E 'bluetooth|btlfx' || echo '(none)'"

# --- USB: the dongle and whatever attached to it
run usb-full.txt "every USB device with its properties and children (an empty child list = nothing configured it)" \
    ioreg -p IOService -r -c IOUSBHostDevice -l -w0
for n in BCM20702A0 "Bluetooth USB Host Controller" "WSM Bluetooth"; do
    run usb.txt "ioreg -r -n \"$n\"" ioreg -r -n "$n" -l -w0
done
run usb.txt "every device on the USB plane (compact)" ioreg -p IOUSB -w0
# bluetoothd (bm3_usb) takes a USB controller only on an internal port (type 255): the ports' types decide it
run ports.txt "xHCI controllers, their ports (number, type) and devices: wsm-bt-usbmap.sh list" \
    bash "$(cd "$(dirname "$0")" && pwd)/wsm-bt-usbmap.sh" list
run ports.txt "port nodes with all their properties (UsbConnector, usb-port-type, port, usb-port-number, locationID)" \
    sh -c "ioreg -p IOService -l -w0 | awk '/\\+-o .*<class AppleUSB[0-9]*XHCIPort|<class AppleUSBHostPort/ {p=1} /\\+-o / && !/XHCIPort|HostPort/ {p=0} p'"
run ports.txt "xHCI controllers (the USB map matches one by name and class)" ioreg -p IOService -r -c AppleUSBXHCI -w0 -d 1 -l
run usb.txt "devices by vendor id (2652 Broadcom, 1452 Apple, 32903 Intel, 4660 QEMU test ids)" \
    sh -c "ioreg -p IOUSB -l -w0 | grep -E '\"(idVendor|idProduct|bDeviceClass|bDeviceSubClass|bDeviceProtocol|bcdDevice|USB Product Name|USB Vendor Name|kUSBCurrentConfiguration|UsbUserClientOwningTaskName|IOUserClientCreator)\"'"
run usb.txt "system_profiler USB" sh -c "system_profiler SPUSBHostDataType 2>/dev/null || system_profiler SPUSBDataType"

# --- the Bluetooth stack: kernel objects, drivers, user space
run stack.txt "IOBluetooth objects" sh -c "ioreg -l -w0 | grep -E '^[ |]*\\+-o .*(Bluetooth|BlueTool|HCI)' | head -n 80"
run stack.txt "IOBluetoothHCIController" ioreg -r -c IOBluetoothHCIController -l -w0
run stack.txt "IOBluetoothHostControllerTransport (none = no transport bound)" ioreg -r -c IOBluetoothHostControllerTransport -l -w0
run stack.txt "loaded kexts (Bluetooth, Lilu, BlueToolFixup, USB, WSM)" \
    sh -c "kmutil showloaded --list-only 2>/dev/null | grep -i -E 'blue|lilu|usb|wsm|brcm|intel' || kextstat 2>/dev/null | grep -i -E 'blue|lilu|wsm'"
run stack.txt "system extensions (DriverKit)" systemextensionsctl list
run stack.txt "DriverKit extensions shipped with macOS (a Bluetooth USB dext would be here)" \
    sh -c "ls /System/Library/DriverExtensions 2>/dev/null | grep -i -E 'blue|usb|hci' || echo '(none matching)'; ls /Library/DriverExtensions 2>/dev/null"
# shellcheck disable=SC2016 # expanded by the inner sh
run stack.txt "Bluetooth transport kexts in this macOS and what they match" sh -c '
    for k in /System/Library/Extensions/IOBluetoothFamily.kext/Contents/PlugIns/*.kext /System/Library/Extensions/*Bluetooth*.kext; do
        [ -d "$k" ] || continue
        echo "== $k"
        plutil -p "$k/Contents/Info.plist" 2>/dev/null |
            grep -E "\"(IOClass|IOProviderClass|IOProbeScore|idVendor|idProduct|bDeviceClass|bDeviceSubClass|bInterfaceClass|bInterfaceSubClass|IOPropertyMatch|IONameMatch|CFBundleIdentifier)\"" | sort | uniq -c | sort -rn | head -n 40
    done'
run stack.txt "bluetoothd job" sh -c "launchctl print system/com.apple.bluetoothd 2>&1 | grep -E 'state|pid|runs|last exit|immediate reason|path' ; launchctl print-disabled system | grep -i blue || echo '(not disabled)'"
run stack.txt "Bluetooth processes" sh -c "ps -axo pid,etime,command | grep -i -E 'bluetoothd|BlueTool|bluetoothuserd|bluetoothaudiod' | grep -v grep"
run stack.txt "BlueTool and its scripts" sh -c "ls -la /usr/sbin/BlueTool /etc/bluetool 2>&1"
run stack.txt "system_profiler Bluetooth" system_profiler SPBluetoothDataType
# what bluetoothd's USB transport searches the IORegistry for (the name, classes and keys it names); no `strings`:
# that needs the Xcode command line tools
run bluetoothd.txt "bluetoothd: strings near its USB controller lookup (bm3_usb)" sh -c "LC_ALL=C grep -a -o -E '[[:print:]]{5,}' /usr/sbin/bluetoothd |
    grep -E 'USB Host Controller|bm3_usb|IOUSBHost|IOUSBDevice|idVendor|idProduct|ProductAndVendor|InternalController|ExternalDongle|IONameMatch|IOProviderClass|USB Product Name|kUSB' | sort | uniq | head -n 200"
run bluetoothd.txt "the USB controller's IORegistry name (bluetoothd on macOS 12+ looks for \"Bluetooth USB Host Controller\")" \
    sh -c "ioreg -p IOUSB -w0 | grep -E 'Bluetooth|BCM|WSM' || echo '(no Bluetooth-like name on the USB plane)'"

# --- logs
LAST="--last ${MIN}m"
{
    run logs-bluetooth.txt "subsystem com.apple.bluetooth" sh -c "log show $LAST --info --style compact --predicate 'subsystem BEGINSWITH \"com.apple.bluetooth\"' | tail -n 1500"
    run logs-bluetooth.txt "bluetoothd's USB transport (bm3_usb): which controller it looks for" sh -c "log show $LAST --info --style compact --predicate 'process == \"bluetoothd\" AND eventMessage CONTAINS \"bm3_usb\"' | tail -n 300"
    run logs-bluetooth.txt "bluetoothd, BlueTool" sh -c "log show $LAST --info --style compact --predicate 'process == \"bluetoothd\" OR process == \"BlueTool\" OR process == \"bluetoothuserd\"' | tail -n 1500"
    run logs-kernel.txt "kernel: USB and Bluetooth" sh -c "log show $LAST --style compact --predicate 'process == \"kernel\" AND (eventMessage CONTAINS[c] \"IOUSB\" OR eventMessage CONTAINS[c] \"Bluetooth\" OR eventMessage CONTAINS[c] \"BCM\" OR eventMessage CONTAINS[c] \"wsm\")' | tail -n 1500"
    run logs-kernel.txt "Lilu, BlueToolFixup (btlfx)" sh -c "log show $LAST --style compact --predicate 'eventMessage CONTAINS \"btlfx\" OR eventMessage CONTAINS \"Lilu\" OR eventMessage CONTAINS \"BlueToolFixup\"' | tail -n 400"
    run logs-kernel.txt "launchd about bluetoothd (exit codes, respawns)" sh -c "log show $LAST --style compact --predicate 'process == \"launchd\" AND eventMessage CONTAINS \"bluetoothd\"' | tail -n 200"
}
run crashes.txt "crash and panic reports (Bluetooth, panics)" \
    sh -c "ls -lt /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | grep -i -E 'blue|panic' | head -n 30"
run crashes.txt "newest panic report (head)" \
    sh -c "f=\$(ls -t /Library/Logs/DiagnosticReports/*panic* 2>/dev/null | head -n 1); [ -n \"\$f\" ] && head -n 60 \"\$f\" || echo '(none)'"

# --- OpenCore (sudo): what is injected, the Bluetooth NVRAM keys and boot-args it sets, the SMBIOS model
if [ -n "$SUDO" ]; then
    EFI=$(diskutil list | awk '/OPENCORE/ {print $NF}' | head -n 1)
    if [ -n "$EFI" ]; then
        MP=$(diskutil info "$EFI" | awk -F': *' '/Mount Point/ {print $2}')
        MOUNTED_HERE=""
        if [ -z "$MP" ]; then
            $SUDO diskutil mount readOnly "$EFI" >/dev/null 2>&1 && MOUNTED_HERE=1
            MP=$(diskutil info "$EFI" | awk -F': *' '/Mount Point/ {print $2}')
        fi
        P="$MP/EFI/OC/config.plist"
        PB=/usr/libexec/PlistBuddy
        if [ -f "$P" ]; then
            run opencore.txt "Kernel > Add (order matters: Lilu before its plug-ins)" sh -c "
                i=0; while $PB -c \"Print :Kernel:Add:\$i:BundlePath\" '$P' >/dev/null 2>&1; do
                    echo \"\$i \$($PB -c \"Print :Kernel:Add:\$i:BundlePath\" '$P') enabled=\$($PB -c \"Print :Kernel:Add:\$i:Enabled\" '$P') min=\$($PB -c \"Print :Kernel:Add:\$i:MinKernel\" '$P' 2>/dev/null) max=\$($PB -c \"Print :Kernel:Add:\$i:MaxKernel\" '$P' 2>/dev/null)\"
                    i=\$((i+1)); done"
            run opencore.txt "EFI/OC/Kexts" ls "$MP/EFI/OC/Kexts"
            run opencore.txt "Kernel > Quirks > ExtendBTFeatureFlags" $PB -c "Print :Kernel:Quirks:ExtendBTFeatureFlags" "$P"
            run opencore.txt "NVRAM > Add > $GUID: boot-args" $PB -c "Print :NVRAM:Add:$GUID:boot-args" "$P"
            run opencore.txt "NVRAM > Add > $GUID: Bluetooth keys" sh -c "$PB -c 'Print :NVRAM:Add:$GUID' '$P' | grep -i -A1 bluetooth || echo '(none)'"
            run opencore.txt "NVRAM > Delete > $GUID" $PB -c "Print :NVRAM:Delete:$GUID" "$P"
            run opencore.txt "PlatformInfo > Generic > SystemProductName (serials not collected)" $PB -c "Print :PlatformInfo:Generic:SystemProductName" "$P"
            run opencore.txt "OpenCore version" sh -c "nvram 4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102:opencore-version 2>/dev/null || echo '(unknown)'"
        else
            echo "### OpenCore: $EFI mounted at '$MP' has no EFI/OC/config.plist" >> "$OUT/opencore.txt"
        fi
        [ -n "$MOUNTED_HERE" ] && $SUDO diskutil unmount "$EFI" >/dev/null 2>&1
    else
        echo "### OpenCore: no OPENCORE partition found" >> "$OUT/opencore.txt"
    fi
else
    echo "### OpenCore: skipped (needs passwordless sudo)" >> "$OUT/opencore.txt"
fi

tar -czf "$OUT.tgz" -C /tmp "$(basename "$OUT")" && echo "done: $OUT.tgz" || echo "done: $OUT"
