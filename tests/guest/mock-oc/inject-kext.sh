#!/bin/sh
# Stand-in for packaging/qemu/virtio-fs-wsm/inject-kext.sh on $MOCK_EFI_MOUNT: appends (or removes) a Kernel > Add
# entry with the comment com.wsm.dev, through the PlistBuddy mock, and copies the kext to EFI/OC/Kexts. Same arguments:
# <Name.kext> [remove].
set -e
P=$MOCK_EFI_MOUNT/EFI/OC/config.plist
PB=$(dirname "$0")/PlistBuddy
NAME=$(basename "$1")
i=0
while "$PB" -c "Print :Kernel:Add:$i:BundlePath" "$P" >/dev/null 2>&1; do
    if [ "$("$PB" -c "Print :Kernel:Add:$i:BundlePath" "$P")" = "$NAME" ]; then "$PB" -c "Delete :Kernel:Add:$i" "$P"; else i=$((i + 1)); fi
done
rm -rf "$MOCK_EFI_MOUNT/EFI/OC/Kexts/$NAME"
if [ "${2:-}" != remove ]; then
    mkdir -p "$MOCK_EFI_MOUNT/EFI/OC/Kexts"
    cp -R "$1" "$MOCK_EFI_MOUNT/EFI/OC/Kexts/$NAME"
    "$PB" -c "Add :Kernel:Add:$i dict" "$P"
    "$PB" -c "Add :Kernel:Add:$i:BundlePath string $NAME" "$P"
    "$PB" -c "Add :Kernel:Add:$i:Comment string com.wsm.dev" "$P"
    "$PB" -c "Add :Kernel:Add:$i:Enabled bool true" "$P"
fi
