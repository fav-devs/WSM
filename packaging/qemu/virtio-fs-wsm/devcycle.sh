#!/bin/bash
# Dev VM kext cycle (run from Git Bash): devcycle.sh <Name.kext.tgz> <bundle-id> [test-script-on-guest]
# injects the kext into the DEV VM's OpenCore copy, reboots it, loads the kext with kmutil, runs the optional guest test script. Needs ssh alias wsmdev (port 2223).
set -e
T="$1"; BID="$2"; TEST="$3"; H=wsmdev; D="$(cd "$(dirname "$0")" && pwd)"; NAME=$(basename "$T" .tgz)
scp -q "$T" "$D/inject-kext.sh" $H:/tmp/
ssh $H "cd /tmp && rm -rf $NAME && tar xzf $(basename $T) && sudo -n bash /tmp/inject-kext.sh /tmp/$NAME | tail -2; sudo -n shutdown -r now" >/dev/null 2>&1 || true
sleep 50
for i in $(seq 1 60); do ssh -o ConnectTimeout=5 $H 'echo up' >/dev/null 2>&1 && break; sleep 10; done
ssh $H "sudo -n kmutil load -b $BID 2>&1 | tail -2; kmutil showloaded --list-only 2>/dev/null | grep -i ${BID##*.} | head -2"
[ -n "$TEST" ] && { scp -q "$TEST" $H:/tmp/devtest.sh; ssh $H 'bash /tmp/devtest.sh' 2>&1; }
true
