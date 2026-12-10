#!/bin/bash
# Installs (or updates) wsm-macfsd on THIS Mac. Run it yourself, in Terminal, from the folder that holds WsmMacFS.app:
#     sudo ./install-macfsd.sh
# It never asks for a password itself. Safe to run again: it stops the running copy, replaces it, and starts it again.
#   /Library/Application Support/WSM/WsmMacFS.app    the daemon (root:wheel, not writable by anyone else)
#   /Library/LaunchDaemons/com.wsm.macfsd.plist      launchd job (root:wheel 644)
#   /var/log/wsm-macfsd.log                          log
set -euo pipefail
if [ "$(id -u)" != "0" ]; then
    echo "run with sudo: sudo $0" >&2
    exit 1
fi

LABEL=com.wsm.macfsd
HERE="$(cd "$(dirname "$0")" && pwd)"
APP_DIR="/Library/Application Support/WSM"
APP="$APP_DIR/WsmMacFS.app"
PLIST="/Library/LaunchDaemons/$LABEL.plist"
LOG=/var/log/wsm-macfsd.log

if [ ! -x "$HERE/WsmMacFS.app/Contents/MacOS/wsm-macfsd" ] || [ ! -f "$HERE/$LABEL.plist" ]; then
    echo "WsmMacFS.app and $LABEL.plist must be next to this script (unpack WsmMacFS.app.tgz first)" >&2
    exit 1
fi
plutil -lint "$HERE/$LABEL.plist" >/dev/null
codesign --verify --strict "$HERE/WsmMacFS.app" || { echo "WsmMacFS.app has a broken signature; rebuild it" >&2; exit 1; }

echo "== stop the running copy (if any)"
launchctl bootout "system/$LABEL" 2>/dev/null || true
for _ in $(seq 1 30); do
    pgrep -x wsm-macfsd >/dev/null 2>&1 || break
    sleep 1
done
if pgrep -x wsm-macfsd >/dev/null 2>&1; then
    echo "wsm-macfsd is still running; stop it (sudo launchctl bootout system/$LABEL) and try again" >&2
    exit 1
fi

echo "== install $APP"
mkdir -p "$APP_DIR"
chown root:wheel "$APP_DIR"
chmod 755 "$APP_DIR"
rm -rf "$APP.new"
ditto "$HERE/WsmMacFS.app" "$APP.new"
xattr -dr com.apple.quarantine "$APP.new" 2>/dev/null || true
chown -R root:wheel "$APP.new"
chmod -R go-w "$APP.new"
rm -rf "$APP"
mv "$APP.new" "$APP"

echo "== install $PLIST"
install -m 644 -o root -g wheel "$HERE/$LABEL.plist" "$PLIST"
touch "$LOG"
chown root:wheel "$LOG"
chmod 644 "$LOG"

echo "== start"
launchctl enable "system/$LABEL" 2>/dev/null || true
launchctl bootstrap system "$PLIST"
sleep 2
launchctl print "system/$LABEL" 2>/dev/null | grep -E "^[[:space:]]*(state|pid|last exit code) =" || true
tail -n 5 "$LOG" 2>/dev/null || true

cat <<EOF

wsm-macfsd is installed and running.

ONE MORE STEP (once, and again after every rebuild of WsmMacFS.app): give it Full Disk Access, or folders such as
Desktop, Documents and Downloads stay closed to Windows.
  1. Open System Settings > Privacy & Security > Full Disk Access.
  2. If WsmMacFS is already in the list (an older build), select it and click "-" to remove it.
  3. Click "+", press Cmd+Shift+G, type:  $APP
     then click Open, and turn WsmMacFS on.
  4. Restart the daemon so it picks the grant up at once:
         sudo launchctl kickstart -k system/$LABEL
     (otherwise it notices within a minute).

Check:  sudo launchctl print system/$LABEL     and     tail -f $LOG
EOF
