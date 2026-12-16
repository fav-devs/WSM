#!/bin/bash
# WSM Zero-Touch Guest Bootstrapper
# 1. Mounts Windows W:\ (F:\WSM\fs) natively at /Volumes/WSM (smb://10.0.2.2/qemu)
# 2. Creates ~/WSM symlink and auto-mount LaunchAgent (com.wsm.mount)
# 3. Compiles and registers wsm-guest-agent (rootless windows + clipboard + input)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

echo "==> [1/3] Mounting Windows WSM Drive (W:\ <-> /Volumes/WSM)..."
sudo mkdir -p /Volumes/WSM
mount_smbfs -N //guest@10.0.2.2/qemu /Volumes/WSM 2>/dev/null || true
ln -sfn /Volumes/WSM "$HOME/WSM"

mkdir -p "$HOME/Library/LaunchAgents"
cat > "$HOME/Library/LaunchAgents/com.wsm.mount.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>com.wsm.mount</string>
    <key>ProgramArguments</key>
    <array>
        <string>/bin/sh</string>
        <string>-c</string>
        <string>mkdir -p /Volumes/WSM && mount_smbfs -N //guest@10.0.2.2/qemu /Volumes/WSM</string>
    </array>
    <key>RunAtLoad</key><true/>
</dict>
</plist>
EOF
launchctl load -w "$HOME/Library/LaunchAgents/com.wsm.mount.plist" 2>/dev/null || true

echo "==> [2/3] Building wsm-agent (its guest mode is the legacy wsm-guest-agent)..."
# The source path must not contain spaces; build-all.sh signs with the stable identity when there is one.
OUT=$(mktemp -d /tmp/wsm-agent-build.XXXXXX)
sh "$SCRIPT_DIR/build-all.sh" --only wsm-agent --out "$OUT"
mkdir -p "$HOME/bin"
cp "$OUT"/* "$HOME/bin/"
rm -rf "$OUT"

echo "==> [3/3] Registering LaunchAgent (com.wsm.guestagent)..."
sed "s#/Users/wsm/#$HOME/#g" "$SCRIPT_DIR/com.wsm.guestagent.plist" > "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist"
launchctl unload "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist" 2>/dev/null || true
launchctl load -w "$HOME/Library/LaunchAgents/com.wsm.guestagent.plist"

echo "==> WSM Guest integration complete! Windows W:\ is live at /Volumes/WSM and ~/WSM."
