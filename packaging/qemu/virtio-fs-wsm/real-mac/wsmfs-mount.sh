#!/bin/bash
# Runs in the Mac at boot (LaunchDaemon com.wsm.wsmfs.mount): waits for the wsm-fs-pci device, loads the kext if needed and mounts the Windows folder.
MP="${WSMFS_MOUNTPOINT:-/Volumes/Windows}"
for i in $(seq 1 120); do
  kmutil showloaded --list-only 2>/dev/null | grep -q com.wsm.kext.WsmFsClient || kmutil load -b com.wsm.kext.WsmFsClient >/dev/null 2>&1
  sysctl -n vfs.wsmfs.spin_us >/dev/null 2>&1 && ioreg -c WsmFsPCI 2>/dev/null | grep -q WsmFsPCI && break
  sleep 2
done
mount | grep -q " on $MP (wsmfs" && exit 0
mkdir -p "$MP"
ok=0
for i in $(seq 1 30); do
  /usr/local/libexec/mount_wsmfs -o uid="${WSMFS_UID:-501}",gid="${WSMFS_GID:-20}" wsmfs "$MP" && { ok=1; break; }
  kmutil load -b com.wsm.kext.WsmFsClient >/dev/null 2>&1   # the kext may have refused to register early in boot (it waits for the VFS layer)
  sleep 2
done
[ "$ok" = 1 ] || exit 1
# Never let Spotlight index the Windows drives (it would read every file of a whole disk)
mdutil -i off "$MP" >/dev/null 2>&1
exit 0
