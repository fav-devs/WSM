#!/bin/sh
# Runs in macOS Recovery (Terminal), after macOS is installed and before its first boot. Copies the
# provisioning payload and the first-boot LaunchDaemon onto the installed system's Data volume and
# marks Setup Assistant done, so the first boot goes straight to wsm-firstboot.sh and then to the
# login window (or the automatic login). Nothing on the sealed system volume is touched.
#
#   sh /Volumes/WSMPROV/wsm-stage-firstboot.sh [--prov <dir>] [--data <dir>] [--dry-run]
#     --prov  the provisioning volume (default: the directory of this script)
#     --data  the Data volume's mount point (default: found like wsm-offline-setup.sh does)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
PROV=$HERE D="" DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --prov) PROV=$2; shift 2 ;;
        --data) D=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "usage: $0 [--prov <dir>] [--data <dir>] [--dry-run]" >&2; exit 2 ;;
    esac
done
log() { echo "wsm-stage: $*"; }
die() { echo "wsm-stage: $*" >&2; exit 1; }
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }

for f in wsm-provision.conf wsm-firstboot.sh com.wsm.firstboot.plist; do
    [ -f "$PROV/$f" ] || die "$PROV/$f missing (not a WSM provisioning volume?)"
done

if [ -z "$D" ]; then
    for v in /Volumes/*; do
        case "$v" in */Installer|*/RECOVERY|*/WSMPAYLOAD|*/WSMPROV) continue ;; esac
        if diskutil info "$v" 2>/dev/null | grep -q "APFS Volume Role: *Data"; then D=$v; fi
        if [ -z "$D" ] && [ -d "$v - Data/private/var" ]; then D="$v - Data"; fi
    done
fi
[ -n "$D" ] && [ -d "$D/private/var" ] || die "no Data volume found (mount it in Disk Utility, or pass --data)"
log "data volume: $D"

T="$D/Library/WSM/firstboot"
run mkdir -p "$T" "$D/Library/LaunchDaemons" "$D/private/var/db"
run chmod 700 "$D/Library/WSM/firstboot"
# A fresh copy every time: staging twice must not mix two payloads.
if [ -d "$T/payload" ]; then run rm -rf "$T/payload"; fi
run cp -R "$PROV" "$T/payload"
run rm -f "$T/payload/wsm-stage-firstboot.sh"
run chmod -R go-rwx "$T/payload"
run cp "$PROV/wsm-firstboot.sh" "$T/wsm-firstboot.sh"
run chmod 755 "$T/wsm-firstboot.sh"
run cp "$PROV/com.wsm.firstboot.plist" "$D/Library/LaunchDaemons/com.wsm.firstboot.plist"
run chmod 644 "$D/Library/LaunchDaemons/com.wsm.firstboot.plist"
# launchd ignores a daemon plist that is not owned by root.
if [ "$DRY" = 0 ]; then
    chown -R 0:0 "$D/Library/WSM" "$D/Library/LaunchDaemons/com.wsm.firstboot.plist" 2>/dev/null ||
        log "warning: could not chown to root (fine in tests, not in Recovery)"
fi
# Setup Assistant must not start before the first-boot job has created the account.
run touch "$D/private/var/db/.AppleSetupDone"
# Previous runs of the job (re-staging an installed system) start over.
run rm -rf "$T/steps" "$T/done" "$T/attempts"
run sync
log "staged: first boot will run /Library/WSM/firstboot/wsm-firstboot.sh"
