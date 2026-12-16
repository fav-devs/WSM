#!/bin/bash
# Runs inside a WSM Mac as: sudo bash inject-kext.sh <Name.kext dir> [remove]
# Adds a kext to the OpenCore image's EFI/OC/Kexts and a Kernel>Add entry, so it loads at the next boot.
# Shipped in the guest payload: `wsmg memory kext install` runs it for WsmBus.kext (the user's own Mac, on request or
# on a provisioned first install). Development: the dev VM only, never the owner's Mac.
set -e
K="$1"; NAME=$(basename "$K"); BIN=$(basename "$K" .kext)
EFI=$(diskutil list | awk '/OPENCORE/ {print $NF}' | head -1)
[ -n "$EFI" ] || { echo "OpenCore EFI partition not found"; exit 1; }
diskutil mount "$EFI" >/dev/null
OC=/Volumes/OPENCORE/EFI/OC; P=$OC/config.plist; PB=/usr/libexec/PlistBuddy
cp "$P" "$P.bak-$(date +%s)" 2>/dev/null || true
# drop an existing entry for this bundle
i=0; while $PB -c "Print :Kernel:Add:$i:BundlePath" "$P" >/dev/null 2>&1; do
  if [ "$($PB -c "Print :Kernel:Add:$i:BundlePath" "$P")" = "$NAME" ]; then $PB -c "Delete :Kernel:Add:$i" "$P"; else i=$((i+1)); fi; done
rm -rf "$OC/Kexts/$NAME"
if [ "$2" != "remove" ]; then
  cp -R "$K" "$OC/Kexts/$NAME"
  N=$($PB -c "Print :Kernel:Add" "$P" | grep -c "^    Dict")
  $PB -c "Add :Kernel:Add:$N dict" "$P"
  # a codeless kext (a USB map) has no executable, and OpenCore skips an entry whose ExecutablePath is missing
  EXE="Contents/MacOS/$BIN"; [ -f "$K/$EXE" ] || EXE=""
  for kv in "BundlePath string $NAME" "Comment string com.wsm.dev" "Enabled bool true" "ExecutablePath string $EXE" "PlistPath string Contents/Info.plist" "Arch string x86_64" "MinKernel string 20.0.0" "MaxKernel string"; do
    # shellcheck disable=SC2086 # split "key type value" on purpose
    set -- $kv; key=$1; typ=$2; shift 2; $PB -c "Add :Kernel:Add:$N:$key $typ $*" "$P"; done
fi
$PB -c "Print :Kernel:Add" "$P" | grep -E "BundlePath|Enabled"
sync
# Spotlight (mdsync) can hold the volume for a moment: the change is written, so a busy unmount is retried, never an error
for t in 1 2 3 4 5; do diskutil unmount "$EFI" >/dev/null 2>&1 && break
  [ $t = 5 ] && echo "note: $EFI is still mounted (busy); the change is saved, it unmounts at restart"; sleep 2; done
echo "done: $NAME $([ "$2" = remove ] && echo removed || echo injected) (reboot the dev VM)"
