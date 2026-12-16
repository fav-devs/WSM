#!/bin/sh
# The watchdog's command line (`wsm-agent watchdog`, docs/guest-watchdog.md; built alone here with
# WSM_WATCHDOG_STANDALONE): scan, config/set, test-notify, status and history, and
# the daemon itself in its non-macOS form (sleep ticks instead of kqueue; same engine) on a folder of reports.
# The detection logic has its own unit tests (test_watchdog.c).
#   sh test-watchdog.sh <repo root> <tmp dir>
# shellcheck disable=SC2016  # sh -c bodies take their values as "$1" on purpose
set -eu
R=$1
T=$2/watchdog-cli
rm -rf "$T"; mkdir -p "$T/reports" "$T/support"
S=$R/src/wsm-guest-agent
F=$R/tests/fixtures/watchdog
${CC:-cc} -std=c99 -O1 -Wall -Wextra -Werror -DWSM_WATCHDOG_STANDALONE -o "$T/watchdog" "$S/watchdog/wsm_watchdog_main.c" "$S/watchdog/wsm_watchdog_engine.c" \
    "$S/watchdog/wsm_watchdog_core.c" "$S/common/wsm_json.c" "$S/common/wsm_b64.c" "$S/common/wsm_outbox.c"
W="$T/watchdog"
export WSM_SUPPORT_DIR="$T/support" WSM_WATCHDOG_REPORTS="$T/reports"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
# shellcheck disable=SC2329  # called through expect
contains() { printf '%s' "$1" | grep -qF -- "$2"; }
# shellcheck disable=SC2329
rc_is() { want=$1; shift; set +e; "$@" >/dev/null 2>&1; got=$?; set -e; [ "$got" = "$want" ]; }
# shellcheck disable=SC2329
json_ok() { printf '%s' "$1" | python3 -c 'import json,sys; [json.loads(l) for l in sys.stdin.read().splitlines() if l.strip()]'; }
# shellcheck disable=SC2329  # called through expect
wait_for() {   # <seconds> <command...>: until the command succeeds
    n=$1; shift
    i=0
    while [ "$i" -lt $((n * 10)) ]; do "$@" && return 0; i=$((i + 1)); sleep 0.1; done
    return 1
}

expect "usage: exit 2" rc_is 2 "$W"
expect "status before any run: exit 3" rc_is 3 "$W" status
expect "status --json before any run" contains "$("$W" status --json || true)" '"running":false'

out=$("$W" scan "$F/panic-full-2026-12-14-101502.0002.panic")
expect "scan: panic, process, cause" contains "$out" '"kind":"panic","process":"bluetoothd","cause":"Kernel trap at 0xffffff8013b1e2a7, type 14=page fault in pmap_page_protect_options"'
expect "scan: the toast" contains "$out" "toast: macOS restarted after a kernel panic"
expect "scan: ignored type said so" contains "$("$W" scan "$F/mds_stores_2026-12-14-140000.cpu_resource.ips")" "does not alert on"
expect "scan: not a report: exit 1" rc_is 1 "$W" scan "$F/ps-1.txt"

expect "set: bad key" rc_is 2 "$W" set frob 1
expect "set: bad value" rc_is 2 "$W" set loop_runs 1
"$W" set loop_runs 8 > /dev/null
"$W" set notify on > /dev/null   # opt-in; the checks below are about notifications
expect "config shows the change" contains "$("$W" config)" "loop_runs = 8"
expect "config file written" grep -qx "loop_runs = 8" "$T/support/watchdog/watchdog.conf"

"$W" test-notify > /dev/null
first() { for f in "$@"; do [ -e "$f" ] && { echo "$f"; return; }; done; }
count() { n=0; for f in "$@"; do [ -e "$f" ] && n=$((n + 1)); done; echo "$n"; }
nf=$(first "$T/support/outbox/"*-N-wd-*.line)
expect "test-notify queued an N line" [ -n "$nf" ]
expect "the N line is the host contract" sh -c 'cut -c3- "$1" | base64 -d | python3 -c "import json,sys; d=json.load(sys.stdin); assert d[\"bundle\"]==\"com.wsm.watchdog\" and d[\"app\"]==\"WSM Watchdog\" and d[\"id\"].startswith(\"wd-\"), d"' _ "$nf"
rm -f "$T/support/outbox/"*.line

# The daemon: a report arrives while it runs.
WSM_WATCHDOG_TICK_S=1 "$W" run 2> "$T/run.log" &
pid=$!
expect "daemon writes its state" wait_for 10 test -f "$T/support/watchdog/state.json"
cp "$F/swift-frontend-2026-12-14-120041.ips" "$T/reports/"
cp "$F/panic-full-2026-12-13-224110.0001.panic" "$T/reports/"
expect "daemon records the reports" wait_for 15 sh -c '[ "$(grep -c "\"kind\":\"\(panic\|crash\)\"" "$1")" = 2 ]' _ "$T/support/watchdog/history.jsonl"
expect "the panic is in the state" wait_for 5 grep -q '"level":"alert"' "$T/support/watchdog/state.json"
st=$("$W" status)
expect "status: alert and the cause" contains "$st" "alert - kernel panic just now: pmap_page_protect: page 0x7f3a2 is not managed"
expect "status: the suggested action" contains "$st" "sudo launchctl disable system/com.apple.bluetoothd"
expect "status: running" contains "$st" ", running"
js=$("$W" status --json)
expect "status --json parses, running" sh -c 'printf "%s" "$1" | python3 -c "import json,sys; d=json.load(sys.stdin); assert d[\"running\"] is True and d[\"level\"]==\"alert\" and d[\"last_panic\"][\"process\"]==\"bluetoothd\", d"' _ "$js"
h=$("$W" history)
expect "history: the crash" contains "$h" "crash      swift-frontend: EXC_BAD_ACCESS (SIGSEGV)"
expect "history: notified" contains "$h" "[notified]"
expect "history --json is JSONL" json_ok "$("$W" history --json)"
expect "history -n 1: one line" [ "$("$W" history --json -n 1 | wc -l)" -eq 1 ]
expect "toasts queued (panic, crash)" [ "$(count "$T/support/outbox/"*-N-*.line)" = 2 ]
expect "one G line for the host" [ "$(count "$T/support/outbox/"*-G.line)" = 1 ]
g=$(first "$T/support/outbox/"*-G.line)
expect "G line: level and summary" sh -c 'cut -c3- "$1" | base64 -d | python3 -c "import json,sys; d=json.load(sys.stdin); assert d[\"v\"]==1 and d[\"level\"]==\"alert\" and \"kernel panic\" in d[\"summary\"], d"' _ "$g"
kill "$pid"
wait "$pid" || true
expect "daemon stops on SIGTERM" grep -q "stopped" "$T/run.log"
expect "after stop: not running" contains "$("$W" status)" "NOT running"
# Restarted: the reports already handled are not reported again.
WSM_WATCHDOG_TICK_S=1 "$W" run 2> "$T/run2.log" &
pid=$!
expect "restart: started" wait_for 10 grep -q "started" "$T/run2.log"
kill "$pid"
wait "$pid" || true
expect "restart: nothing reported twice" [ "$(grep -c '"kind":"panic"' "$T/support/watchdog/history.jsonl")" = 1 ]

[ "$fail" = 0 ] && echo "watchdog cli: all ok"
exit "$fail"
