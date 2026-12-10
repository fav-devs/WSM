#!/bin/bash
# Removes wsm-macfsd from THIS Mac. Run it yourself, in Terminal:  sudo ./uninstall-macfsd.sh
# It never asks for a password itself. Safe to run again (missing pieces are skipped).
set -euo pipefail
if [ "$(id -u)" != "0" ]; then
    echo "run with sudo: sudo $0" >&2
    exit 1
fi

LABEL=com.wsm.macfsd
APP_DIR="/Library/Application Support/WSM"
APP="$APP_DIR/WsmMacFS.app"
PLIST="/Library/LaunchDaemons/$LABEL.plist"

echo "== stop"
launchctl bootout "system/$LABEL" 2>/dev/null || true
for _ in $(seq 1 30); do
    pgrep -x wsm-macfsd >/dev/null 2>&1 || break
    sleep 1
done

echo "== remove"
rm -f "$PLIST"
rm -rf "$APP" "$APP.new"
rmdir "$APP_DIR" 2>/dev/null || true      # only if nothing else of WSM lives there

cat <<EOF

wsm-macfsd is removed. Windows shows the Mac drive as "not connected" from now on.
Left in place on purpose:
  - the log /var/log/wsm-macfsd.log (delete it if you like);
  - the Full Disk Access entry: remove WsmMacFS in System Settings > Privacy & Security > Full Disk Access
    (or: sudo tccutil reset SystemPolicyAllFiles com.wsm.macfsd).
EOF
