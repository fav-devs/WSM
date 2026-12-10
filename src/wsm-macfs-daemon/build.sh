#!/usr/bin/env bash
# Build wsm-macfsd (WsmMacFS.app) ON the macOS guest over ssh, ad-hoc sign it, package it, copy the package back.
#
# usage (Git Bash on the Windows host):  src/wsm-macfs-daemon/build.sh [ssh-host] [local-out-dir]
#        defaults: ssh-host = wsmdev, out = $TEMP/wsm-macfsd-out.
# Compile + package only: no sudo, nothing installed, nothing loaded; everything on the guest under /tmp/wsm-macfsd-build.
# Output: WsmMacFS.app.tgz = WsmMacFS.app/ + install-macfsd.sh + uninstall-macfsd.sh + com.wsm.macfsd.plist
# Install it on the Mac by hand (README.md): tar -xzf WsmMacFS.app.tgz && sudo ./install-macfsd.sh
set -euo pipefail
HOST="${1:-wsmdev}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$(cd "$HERE/.." && pwd)"
OUT="${2:-${TEMP:-/tmp}/wsm-macfsd-out}"
OUT="$(cygpath -u "$OUT" 2>/dev/null || echo "$OUT")"
B=/tmp/wsm-macfsd-build

mkdir -p "$OUT"
(cd "$HERE" && tar -cf - *.c *.h app/Info.plist com.wsm.macfsd.plist install-macfsd.sh uninstall-macfsd.sh) | \
    ssh -o BatchMode=yes "$HOST" "rm -rf $B && mkdir -p $B/src && tar -C $B/src -xf -"
scp -q "$SRC/wsm-fs-kext/wsm_fs_proto.h" "$SRC/wsm-fs-kext/wsm_fs_uc.h" "$SRC/wsm-macfs/include/wsm_rev_ring.h" \
    "$SRC/wsm-fs-client/wsmfs_fuse.h" "$HOST:$B/src/"

ssh -o BatchMode=yes "$HOST" "bash -s" <<'GUEST'
set -euo pipefail
B=/tmp/wsm-macfsd-build
cd "$B"
SDK="$(xcrun --sdk macosx --show-sdk-path)"
CFLAGS=(-arch x86_64 -isysroot "$SDK" -mmacosx-version-min=13.0 -std=gnu11 -O2 -g -Wall -Wextra -Werror -I src)
FRAMEWORKS=(-framework IOKit -framework CoreFoundation -framework CoreServices -framework SystemConfiguration)
echo "== compile"
xcrun clang "${CFLAGS[@]}" -o wsm-macfsd \
    src/macfsd_main.c src/macfsd_core.c src/macfsd_iokit.c src/macfsd_fsevents.c src/macfsd_user.c \
    src/macfs_server.c src/macfs_guest.c "${FRAMEWORKS[@]}"
./wsm-macfsd --version

echo "== app bundle"
rm -rf WsmMacFS.app pkg WsmMacFS.app.tgz
mkdir -p WsmMacFS.app/Contents/MacOS
cp wsm-macfsd WsmMacFS.app/Contents/MacOS/wsm-macfsd
cp src/app/Info.plist WsmMacFS.app/Contents/Info.plist
plutil -lint WsmMacFS.app/Contents/Info.plist src/com.wsm.macfsd.plist
bash -n src/install-macfsd.sh
bash -n src/uninstall-macfsd.sh
# Ad-hoc signature: the Full Disk Access grant is tied to it, so it must be approved again after every rebuild.
codesign --force --sign - --identifier com.wsm.macfsd WsmMacFS.app
codesign --verify --strict --verbose=2 WsmMacFS.app
codesign -dv WsmMacFS.app 2>&1 | grep -E "Identifier|CDHash|Signature" || true

echo "== package"
mkdir pkg
cp -R WsmMacFS.app pkg/
cp src/install-macfsd.sh src/uninstall-macfsd.sh src/com.wsm.macfsd.plist pkg/
chmod 755 pkg/install-macfsd.sh pkg/uninstall-macfsd.sh
chmod 644 pkg/com.wsm.macfsd.plist
COPYFILE_DISABLE=1 tar -C pkg -czf WsmMacFS.app.tgz WsmMacFS.app install-macfsd.sh uninstall-macfsd.sh com.wsm.macfsd.plist
tar -tzf WsmMacFS.app.tgz
echo "built: $B/WsmMacFS.app.tgz"
GUEST

scp -q "$HOST:$B/WsmMacFS.app.tgz" "$OUT/"
echo "local copy: $OUT/WsmMacFS.app.tgz"
