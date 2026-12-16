#!/bin/bash
# One complete, time-boxed dev-VM kext session: stop the real Mac, boot the overlay VM, inject + load a kext, run a guest test,
# then ALWAYS tear down (kill dev VM, delete overlay) and restart the real Mac. Usage: devsession.sh <Name.kext.tgz> <bundle-id> <guest-test.sh>
T="$1"; BID="$2"; TEST="$3"; D="$(cd "$(dirname "$0")" && pwd)"; V="$LOCALAPPDATA/Programs/WSM/runtime/reims-ctl/vms/wsm-default"
S="timeout 60 ssh -o ConnectTimeout=6 -o BatchMode=yes wsmdev"
# wsmd wants its access token on every request; it writes a new one each time it starts (docs/architecture.md).
wsm_auth() { printf 'Authorization: Bearer %s' "$(tr -d '\r\n' < "$LOCALAPPDATA/WSM/api-token" 2>/dev/null)"; }
restore() {
  powershell -NoProfile -Command "Get-CimInstance Win32_Process -Filter \"Name='qemu-system-x86_64.exe'\" | ? { \$_.CommandLine -like '*wsm-dev*' } | % { Stop-Process -Id \$_.ProcessId -Force }"
  sleep 3; pwsh -NoProfile -File "$D/devvm.ps1" -Discard
  curl -s -H "$(wsm_auth)" -X POST http://127.0.0.1:17421/api/vm/start | head -c 80; echo
  for i in $(seq 1 50); do timeout 20 ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo real-mac-up' 2>/dev/null && break; sleep 10; done
}
trap restore EXIT
stat -c "base before: %s %Y" "$V/disk.qcow2"
curl -s -H "$(wsm_auth)" -X POST http://127.0.0.1:17421/api/vm/stop --max-time 200 | head -c 60; echo
for i in $(seq 1 30); do tasklist | grep -qi qemu-system || break; sleep 5; done
pwsh -NoProfile -File "$D/devvm.ps1" -Setup || exit 1
pwsh -NoProfile -File "$D/devvm.ps1"
for i in $(seq 1 60); do $S 'echo dev-up' 2>/dev/null && break; sleep 10; done
timeout 60 scp -q "$T" "$D/inject-kext.sh" "$TEST" wsmdev:/tmp/
NAME=$(basename "$T" .tgz)
$S "cd /tmp && rm -rf $NAME && tar xzf $(basename $T) && sudo -n bash /tmp/inject-kext.sh /tmp/$NAME | tail -1"
$S 'sudo -n shutdown -r now' >/dev/null 2>&1; sleep 60
for i in $(seq 1 60); do $S 'echo dev-up-again' 2>/dev/null && break; sleep 10; done
$S "sudo -n kmutil load -b $BID 2>&1 | tail -1"
timeout 120 ssh -o ConnectTimeout=6 wsmdev "bash /tmp/$(basename $TEST)" 2>&1 | tail -30
stat -c "base after:  %s %Y" "$V/disk.qcow2"
echo SESSION-DONE
