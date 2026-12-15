#!/bin/sh
# The bridge relays queued lines to stdout, answers PING, honours NOTIFY_ACK, survives garbage,
# and re-sends unacknowledged notifications after a reconnect.
#   sh test-bridge.sh <bridge binary> <tmp dir>
set -eu
B=$1
T=$2/bridge-test
rm -rf "$T"; mkdir -p "$T"
export WSM_SUPPORT_DIR="$T/support"
fail=0
# expect <description> <command...>: passes when the command succeeds.
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
# shellcheck disable=SC2329  # called through expect
has_line() { printf '%s\n' "$1" | grep -qx "$2"; }
count_files() { find "$1" -type f -name '*.line' | wc -l | tr -d ' '; }
# age_sent: pretend everything in sent/ went out a minute ago (re-sent after WSM_RESEND_MS, 30 s).
age_sent() {
    python3 -I -c 'import os, sys, time
for d, _, fs in os.walk(sys.argv[1]):
    for f in fs: t = time.time() - 60; os.utime(os.path.join(d, f), (t, t))' "$T/support/outbox/sent"
}

now_ms=$(python3 -c 'import time; print(int(time.time()*1000))')
mkdir -p "$T/support/outbox/sent" "$T/support/outbox/inflight"
printf 'N eyJpZCI6IjEifQ==' > "$T/support/outbox/${now_ms}-1-0-N-1.line"
printf 'U aHR0cHM6Ly9leGFtcGxlLmNvbS8=' > "$T/support/outbox/${now_ms}-1-1-U.line"
printf 'garbage' > "$T/support/outbox/not-a-spool-file.line"

# PING, an unknown command, an overlong line and a closed stdin.
long=$(python3 -c 'print("X" * 70000)')
out=$(printf 'PING\nFROBNICATE 1\n%s\nPING\n' "$long" | "$B" bridge 2>"$T/err")
expect "PING answered twice" [ "$(printf '%s\n' "$out" | grep -c '^PONG$')" = 2 ]
expect "N relayed" has_line "$out" 'N eyJpZCI6IjEifQ=='
expect "U relayed" has_line "$out" 'U aHR0cHM6Ly9leGFtcGxlLmNvbS8='
expect "foreign file removed" [ ! -e "$T/support/outbox/not-a-spool-file.line" ]
expect "overlong command dropped" grep -q 'too long' "$T/err"
expect "N kept until ACK" [ "$(count_files "$T/support/outbox/sent")" = 1 ]

# Reconnect right away: sent a moment ago, so the host still has time to ACK it.
out=$(printf '' | "$B" bridge 2>/dev/null)
expect "recently sent N not repeated" [ -z "$out" ]
# Reconnect 30 s later without an ACK: the notification comes again (the host de-duplicates by id).
age_sent
out=$(printf '' | "$B" bridge 2>/dev/null)
expect "unacked N re-sent" [ "$out" = 'N eyJpZCI6IjEifQ==' ]
# ACK through the one-shot command, then nothing is pending.
expect "cmd NOTIFY_ACK" "$B" cmd NOTIFY_ACK 1
out=$("$B" drain)
expect "drain empty after ACK" [ -z "$out" ]
refuse "path-like id refused" "$B" cmd NOTIFY_ACK ../../etc
refuse "unknown subcommand refused" "$B" bogus

# pump: what the host's window reporter runs. Host commands come from the host-commands file
# (WindowStreamer::send_guest_command appends to it); events go to stdout; it returns at once.
export WSM_HOST_COMMANDS="$T/host-commands"
rm -f "$T/support/host-seen"
now_ms=$(python3 -c 'import time; print(int(time.time()*1000))')
printf 'N eyJpZCI6IjIifQ==' > "$T/support/outbox/${now_ms}-1-2-N-2.line"
printf 'N eyJpZCI6IjMifQ==' > "$T/support/outbox/${now_ms}-1-3-N-3.line"
out=$("$B" pump)
expect "pump prints both N lines" [ "$(printf '%s\n' "$out" | grep -c '^N ')" = 2 ]
expect "pump marks the host as present" [ -f "$T/support/host-seen" ]
expect "pump: no host-commands file is fine" [ ! -e "$T/host-commands" ]
printf 'NOTIFY_ACK 2\nPING\nNOTIFY_ACK 3' > "$T/host-commands"            # 3 is not finished yet
out=$("$B" pump)
expect "pump prints nothing new" [ -z "$out" ]
expect "pump: ACK 2 done, 3 waits for its newline" [ "$(count_files "$T/support/outbox/sent")" = 1 ]
expect "pump: no PONG on the event stream" [ -z "$out" ]
printf '\n' >> "$T/host-commands"
"$B" pump >/dev/null
expect "pump: ACK 3 done" [ "$(count_files "$T/support/outbox/sent")" = 0 ]
size=$(wc -c < "$T/host-commands" | tr -d ' ')
expect "pump keeps its read position" grep -q "^cur [0-9]* [0-9]* $size 0\$" "$T/support/host-commands.state"
"$B" pump >/dev/null
expect "commands are run once" grep -q "^cur [0-9]* [0-9]* $size 0\$" "$T/support/host-commands.state"
# Busy lock: pump does not wait for it.
if command -v flock >/dev/null 2>&1; then
    start=$(python3 -c 'import time; print(time.time())')
    # shellcheck disable=SC2016  # $1 expands in the inner shell
    flock "$T/support/host-commands.state" sh -c '"$1" pump >/dev/null' sh "$B"
    took=$(python3 -c "import time; print(int(time.time() - $start))")
    expect "pump does not block on a busy lock" [ "$took" -lt 3 ]
fi
exit $fail
