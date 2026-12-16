#!/bin/sh
# wsm-trim.sh's list for the guest watchdog (~/Library/Application Support/WSM/watchdog/wsm-quiet,
# docs/guest-watchdog.md): the launchd jobs WSM turns off and the processes it freezes, written at every connect,
# so the watchdog does not report them as crash loops. Runs the real zsh script with every macOS command stubbed
# (they only log; sudo runs nothing), in a fake HOME. Skipped without zsh.
#   sh test-trim-quiet.sh <repo root> <tmp dir>
# shellcheck disable=SC2016  # the stub bodies are written with single quotes on purpose
set -eu
R=$1
T=$2/trim-quiet
command -v zsh >/dev/null 2>&1 || { echo "test-trim-quiet: zsh not installed, skipped"; exit 0; }
rm -rf "$T"; mkdir -p "$T/bin"
stub() { printf '#!/bin/sh\n%s\n' "$2" > "$T/bin/$1"; chmod 755 "$T/bin/$1"; }
for c in defaults sw_vers killall pkill mdutil pmset log nvram; do stub "$c" 'echo "$0 $*" >> "$MOCK_LOG"; exit 0'; done
stub sudo 'echo "sudo $*" >> "$MOCK_LOG"; exit 0'
stub launchctl 'echo "launchctl $*" >> "$MOCK_LOG"; exit 0'
stub csrutil '[ "${MOCK_SIP:-on}" = off ] && echo "System Integrity Protection status: disabled." || echo "System Integrity Protection status: enabled."'
stub ioreg '[ "${MOCK_BT:-0}" = 1 ] && echo "    \"USB Product Name\" = \"WSM Bluetooth\""; exit 0'
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
run() {   # <home> [VAR=value...]: one connect's trim
    h=$1; shift
    mkdir -p "$h"
    env HOME="$h" PATH="$T/bin:$PATH" MOCK_LOG="$T/mock.log" "$@" zsh "$R/src/wsm-guest/agent/wsm-trim.sh" > "$T/out.txt" 2>&1
}
Q="Library/Application Support/WSM/watchdog/wsm-quiet"

# SIP on, no Bluetooth controller, notifications off (the defaults)
H1="$T/home 1"
run "$H1"
q="$H1/$Q"
expect "the list is written" [ -s "$q" ]
expect "bluetoothd (no controller) is quiet" grep -qx "job com.apple.bluetoothd" "$q"
expect "Notification Center (notifications off) is quiet" grep -qx "job com.apple.notificationcenterui.agent" "$q"
expect "Spotlight helpers are quiet" grep -qx "job com.apple.corespotlightd" "$q"
expect "the trimmed user jobs" grep -qx "job com.apple.tipsd" "$q"
expect "the trimmed system jobs" grep -qx "job com.apple.analyticsd" "$q"
expect "SIP on: the frozen Spotlight processes" sh -c 'grep -qx "proc corespotlightd" "$1" && grep -qx "proc spotlightknowledged" "$1"' _ "$q"
expect "each line once" sh -c '[ "$(grep -v "^#" "$1" | sort | uniq -d | wc -l)" -eq 0 ]' _ "$q"
expect "only comments, job and proc lines" sh -c '! grep -vE "^(#|job [A-Za-z0-9._-]+$|proc [A-Za-z0-9._-]+$)" "$1"' _ "$q"
expect "no temp file left" [ ! -e "$q.new" ]

# SIP off, a Bluetooth controller attached, notifications on: those are kept, so they are not quiet
H2="$T/home 2"
mkdir -p "$H2/Library/Application Support/WSM"
echo on > "$H2/Library/Application Support/WSM/notifications"
run "$H2" MOCK_SIP=off MOCK_BT=1
q="$H2/$Q"
expect "controller attached: bluetoothd is reported again" sh -c '! grep -qx "job com.apple.bluetoothd" "$1"' _ "$q"
expect "notifications on: Notification Center is reported again" sh -c '! grep -qx "job com.apple.notificationcenterui.agent" "$1"' _ "$q"
expect "SIP off: nothing frozen" sh -c '! grep -q "^proc " "$1"' _ "$q"
expect "SIP off: the Spotlight jobs are still WSM's (disabled)" grep -qx "job com.apple.corespotlightd" "$q"

[ "$fail" = 0 ] && echo "trim quiet list: all ok"
exit "$fail"
