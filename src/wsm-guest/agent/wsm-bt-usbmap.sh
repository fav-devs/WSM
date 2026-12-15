#!/bin/bash
# wsm-bt-usbmap.sh - the USB port map that tells macOS WSM's virtual Bluetooth dongle (wsm-bt) is built in.
# docs/virtual-devices.md, "macOS 12+ wants an internal port". Run through `wsmg bluetooth usbmap|install|status|diag`.
#
# macOS 12+'s bluetoothd opens a USB Bluetooth controller itself (bm3_usb) and only takes one on an INTERNAL port: with
# the dongle on an ordinary port it logs "Use internal Bluetooth USB Host Controller" and "Can't obtain vendorID and
# productID -- try again" once a second. A QEMU xHCI has no ACPI _UPC, so none of its ports is internal. Real Macs say
# it in their USB maps (IOUSBHostFamily); hackintoshes ship one as a codeless kext. This writes that kext's Info.plist
# for the controller the dongle is on: every port of that controller as it is now (a map that leaves a port out turns
# it off), and the dongle's port as type 255 (internal). Both key generations are written, UsbConnector/port and macOS
# 26's usb-port-type/usb-port-number (as OpenCore Legacy Patcher's USB-Map-Tahoe does).
#
#   wsm-bt-usbmap.sh list                 controllers, ports (number, type) and USB devices, as the IORegistry has them
#   wsm-bt-usbmap.sh plist <Info.plist>   write the map kext's Info.plist; exit 3 if no wsm-bt dongle is attached
#
# Input: `ioreg -p IOService -l -w0` (tests: WSM_BT_IOREG_FILE). The model the map is for: `sysctl -n hw.model`
# (tests: WSM_BT_MODEL). Read-only apart from the plist it is told to write.
set -u
# the dongle as wsm-bt presents it (identity table in packaging/qemu/wsm-bt/wsm-bt.c): vendor:product, decimal
DONGLES=${WSM_BT_DONGLES:-"2652:8680 1452:33409 32903:41 4660:22338"}   # 0A5C:21E8 05AC:8281 8087:0029 1234:5742

ioreg_text() {
    if [ -n "${WSM_BT_IOREG_FILE:-}" ]; then cat "$WSM_BT_IOREG_FILE"; else ioreg -p IOService -l -w0; fi
}
model() { if [ -n "${WSM_BT_MODEL:-}" ]; then echo "$WSM_BT_MODEL"; else sysctl -n hw.model 2>/dev/null; fi; }

# The IORegistry as records, one per line, tab-separated:
#   C <id> <name> <class>                                     an xHCI controller
#   P <id> <controller id> <name> <class> <port> <type> <locationID>   a port of one
#   D <id> <port id> <name> <vendor> <product> <locationID> <non-removable> <bDeviceClass>   a USB device on a root port
# An unknown value is "-" (never empty: read with a tab IFS would merge the tabs around it).
parse() {
    awk '
    function hexval(h,   i, c, v) { v = 0; h = tolower(h)
        for (i = 1; i <= length(h); i++) { c = index("0123456789abcdef", substr(h, i, 1)); if (c == 0) return -1; v = v * 16 + c - 1 }
        return v }
    function le32(d,   h) {   # <0a000000> -> 10 (ioreg shows data little endian, as the kernel stores it)
        gsub(/[<> ]/, "", d); if (length(d) < 2) return ""
        h = substr(d, 7, 2) substr(d, 5, 2) substr(d, 3, 2) substr(d, 1, 2); return hexval(h) }
    function orq(x) { return x == "" ? "-" : x }
    function flush() {
        if (cur == 0) return
        if (isctl[cur]) printf "C\t%d\t%s\t%s\n", cur, nm[cur], cl[cur]
        else if (isport[cur] && ctl[cur]) printf "P\t%d\t%d\t%s\t%s\t%s\t%s\t%s\n", cur, ctl[cur], nm[cur], cl[cur], orq(pnum[cur]), orq(ptype[cur]), orq(loc[cur])
        else if (vid[cur] != "" && isport[par[cur]]) printf "D\t%d\t%d\t%s\t%s\t%s\t%s\t%s\t%s\n", cur, par[cur], nm[cur], vid[cur], orq(pid[cur]), orq(loc[cur]), orq(nonrem[cur]), orq(dcls[cur])
    }
    /\+-o / {
        flush()
        d = index($0, "+-o "); line = substr($0, d + 4)
        n++; cur = n
        k = index(line, "  <class "); full = substr(line, 1, k - 1); rest = substr(line, k + 9)
        cl[n] = substr(rest, 1, index(rest, ",") - 1)
        a = index(full, "@"); nm[n] = a ? substr(full, 1, a - 1) : full
        at[d] = n; par[n] = (d > 2 && (d - 2) in at) ? at[d - 2] : 0
        isport[n] = (cl[n] ~ /Port$/ && cl[n] ~ /XHCI|USBHost/)
        isctl[n] = (cl[n] ~ /XHCI/ && !isport[n] && cl[n] !~ /Device$/)
        p = par[n]; ctl[n] = 0
        if (isport[n] && isctl[p]) ctl[n] = p
        pnum[n] = ""; ptype[n] = ""; loc[n] = ""; vid[n] = ""; pid[n] = ""; nonrem[n] = ""; dcls[n] = ""
        next
    }
    cur > 0 && /" = / {
        q1 = index($0, "\""); s = substr($0, q1 + 1); q2 = index(s, "\""); key = substr(s, 1, q2 - 1)
        val = substr(s, q2 + 4)
        if (key == "port" && pnum[cur] == "") pnum[cur] = le32(val)
        else if (key == "usb-port-number") pnum[cur] = le32(val)
        else if (key == "UsbConnector" && ptype[cur] == "") ptype[cur] = val + 0
        else if (key == "usb-port-type") ptype[cur] = val + 0
        else if (key == "locationID") loc[cur] = val + 0
        else if (key == "idVendor") vid[cur] = val + 0
        else if (key == "idProduct") pid[cur] = val + 0
        else if (key == "bDeviceClass") dcls[cur] = val + 0
        else if (key == "non-removable") { gsub(/"/, "", val); nonrem[cur] = val }
    }
    END { flush() }'
}

# hex of a port number as 4 little-endian bytes, base64 (plist <data>)
b64le32() {
    local h b i
    h=$(printf '%08x' "$1" | sed 's/\(..\)\(..\)\(..\)\(..\)/\4\3\2\1/')
    b=""
    for i in 0 2 4 6; do b="$b\\x${h:$i:2}"; done
    printf '%b' "$b" | base64
}

records=$(ioreg_text | parse)
dongle=""
for d in $DONGLES; do
    v=${d%%:*} p=${d##*:}
    dongle=$(printf '%s\n' "$records" | awk -F'\t' -v v="$v" -v p="$p" '$1 == "D" && $5 == v && $6 == p { print; exit }')
    [ -n "$dongle" ] && break
done

cmd=${1:-list}
case "$cmd" in
list)
    printf '%s\n' "$records" | awk -F'\t' '
        $1 == "C" { printf "controller %s (%s)\n", $3, $4 }
        $1 == "P" { t = $7 == "-" ? "type ?" : ($7 == 255 ? "type 255 (internal)" : "type " $7)
                    printf "  port %-3s %-28s %s  location 0x%08x\n", $6, $4 " (" $5 ")", t, $8 }
        $1 == "D" { printf "    device %s %04x:%04x on location 0x%08x%s\n", $4, $5, $6, $7, ($8 == "-" ? "" : ", non-removable " $8) }'
    if [ -n "$dongle" ]; then
        # bluetoothd (macOS 26, bm3_usb: GetProductAndVendorID and Found_USB_Dongle) skips every USB device whose
        # bDeviceClass is not 0xE0 (wireless), 0xEF (miscellaneous) or 0xFF (vendor): wsm-bt's composite layout has 0
        dcls=$(printf '%s' "$dongle" | cut -f9)
        case "$dcls" in
        224 | 239 | 255) echo "wsm-bt dongle class: $dcls: one bluetoothd takes (0xE0, 0xEF or 0xFF)" ;;
        *) echo "wsm-bt dongle class: $dcls: bluetoothd skips it (it takes only 0xE0, 0xEF or 0xFF); set bluetooth.layout to \"\" or bluetooth, not composite" ;;
        esac
        # bluetoothd (bm3_usb, macOS 12+) finds the internal controller by its registry name, the USB product string
        dname=$(printf '%s' "$dongle" | cut -f4)
        if [ "$dname" = "Bluetooth USB Host Controller" ]; then
            echo "wsm-bt dongle name: Bluetooth USB Host Controller: what bluetoothd looks for"
        else
            echo "wsm-bt dongle name: $dname: bluetoothd looks for \"Bluetooth USB Host Controller\" (an older wsm-bt, or bluetooth.product overrides the name)"
        fi
        pid_=$(printf '%s' "$dongle" | cut -f3)
        printf '%s\n' "$records" | awk -F'\t' -v id="$pid_" -v n="$(printf '%s' "$dongle" | cut -f4)" '$1 == "P" && $2 == id {
            printf "wsm-bt dongle: %s on port %s, %s\n", n, $6, ($7 == 255 ? "internal (255)" : "not internal (type " ($7 == "-" ? "?" : $7) "): wsmg bluetooth usbmap marks it built in") }'
    else
        echo "wsm-bt dongle: not attached"
    fi
    ;;
plist)
    out=${2:-}
    [ -n "$out" ] || { echo "usage: wsm-bt-usbmap.sh plist <Info.plist>" >&2; exit 2; }
    [ -n "$dongle" ] || { echo "wsm-bt-usbmap: no wsm-bt dongle in the IORegistry (Bluetooth off for this VM, or QEMU without wsm-bt?)" >&2; exit 3; }
    port_id=$(printf '%s' "$dongle" | cut -f3)
    port=$(printf '%s\n' "$records" | awk -F'\t' -v id="$port_id" '$1 == "P" && $2 == id { print; exit }')
    [ -n "$port" ] || { echo "wsm-bt-usbmap: the dongle's port is not under an xHCI controller" >&2; exit 3; }
    ctl_id=$(printf '%s' "$port" | cut -f3)
    ctl=$(printf '%s\n' "$records" | awk -F'\t' -v id="$ctl_id" '$1 == "C" && $2 == id { print; exit }')
    ctl_name=$(printf '%s' "$ctl" | cut -f3)
    ctl_class=$(printf '%s' "$ctl" | cut -f4)
    m=$(model)
    [ -n "$m" ] || { echo "wsm-bt-usbmap: cannot read hw.model" >&2; exit 1; }
    max=0
    ports_xml=""
    while IFS=$'\t' read -r _ id _ name class num type _; do
        [ "$num" != - ] || continue
        kind=PR
        case "$class" in *30*) kind=SS ;; *20*) kind=HS ;; esac
        key=$name
        case "$name" in AppleUSB* | "") key=$(printf '%s%02d' "$kind" "$num") ;; esac
        if [ "$id" = "$port_id" ]; then
            t=255
        elif [ "$type" != - ]; then
            t=$type
        elif [ "$kind" = SS ]; then
            t=3   # USB 3 Type-A
        else
            t=0   # USB 2 Type-A
        fi
        data=$(b64le32 "$num")
        ports_xml="$ports_xml
				<key>$key</key>
				<dict>
					<key>UsbConnector</key>
					<integer>$t</integer>
					<key>port</key>
					<data>$data</data>
					<key>usb-port-number</key>
					<data>$data</data>
					<key>usb-port-type</key>
					<integer>$t</integer>
				</dict>"
        [ "$num" -gt "$max" ] && max=$num
    done <<EOF
$(printf '%s\n' "$records" | awk -F'\t' -v id="$ctl_id" '$1 == "P" && $3 == id')
EOF
    cat > "$out" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>English</string>
	<key>CFBundleGetInfoString</key>
	<string>WSM: the virtual Bluetooth dongle's port is internal (wsmg bluetooth usbmap)</string>
	<key>CFBundleIdentifier</key>
	<string>com.wsm.kext.WsmUSBMap</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>WsmUSBMap</string>
	<key>CFBundlePackageType</key>
	<string>KEXT</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleSignature</key>
	<string>????</string>
	<key>CFBundleVersion</key>
	<string>1.0</string>
	<key>IOKitPersonalities</key>
	<dict>
		<key>WSM-$ctl_name</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>com.apple.driver.AppleUSBHostMergeProperties</string>
			<key>IOClass</key>
			<string>AppleUSBHostMergeProperties</string>
			<key>IONameMatch</key>
			<string>$ctl_name</string>
			<key>IOProviderClass</key>
			<string>$ctl_class</string>
			<key>IOProviderMergeProperties</key>
			<dict>
				<key>port-count</key>
				<data>$(b64le32 "$max")</data>
				<key>ports</key>
				<dict>$ports_xml
				</dict>
			</dict>
			<key>model</key>
			<string>$m</string>
		</dict>
	</dict>
	<key>OSBundleRequired</key>
	<string>Root</string>
</dict>
</plist>
EOF
    echo "usb map: controller $ctl_name ($ctl_class), $(printf '%s\n' "$records" | awk -F'\t' -v id="$ctl_id" '$1 == "P" && $3 == id' | grep -c .) ports, the dongle's port $(printf '%s' "$port" | cut -f6) internal (255), model $m"
    ;;
*) echo "usage: wsm-bt-usbmap.sh list | plist <Info.plist>" >&2; exit 2 ;;
esac
