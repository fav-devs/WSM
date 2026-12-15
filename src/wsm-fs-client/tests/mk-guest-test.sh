#!/bin/bash
# mk-guest-test.sh <WsmFsClient.kext.tgz> <test-body.sh> <out.sh>
# Wraps a guest test body with the user tools (mount_wsmfs, wsmfs_check) embedded as base64, because cycle.sh copies
# only the test script after the dev VM's reboot (which wipes /tmp).
set -euo pipefail
TGZ="$1"; BODY="$2"; OUTF="$3"
T="$(mktemp -d)"; tar -C "$T" -xzf "$TGZ" mount_wsmfs wsmfs_check
{
  echo '#!/bin/bash'
  echo 'cd /tmp && base64 -D > /tmp/wsmtools.tgz <<"WSM_B64"'
  tar -C "$T" -czf - mount_wsmfs wsmfs_check | base64
  echo 'WSM_B64'
  echo 'tar -xzf /tmp/wsmtools.tgz -C /tmp && chmod +x /tmp/mount_wsmfs /tmp/wsmfs_check'
  cat "$BODY"
} > "$OUTF"
rm -rf "$T"
echo "wrote $OUTF ($(wc -c < "$OUTF") bytes)"
