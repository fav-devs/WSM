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

# Reconnect without ACK: the notification comes again (the host de-duplicates by id).
out=$(printf '' | "$B" bridge 2>/dev/null)
expect "unacked N re-sent" [ "$out" = 'N eyJpZCI6IjEifQ==' ]
# ACK through the one-shot command, then nothing is pending.
expect "cmd NOTIFY_ACK" "$B" cmd NOTIFY_ACK 1
out=$("$B" drain)
expect "drain empty after ACK" [ -z "$out" ]
refuse "path-like id refused" "$B" cmd NOTIFY_ACK ../../etc
refuse "unknown subcommand refused" "$B" bogus
exit $fail
