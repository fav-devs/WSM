#!/bin/sh
# wsm-grants.sh against a fake TCC.db with the real macOS 14-26 schema (mocked sqlite3 shell,
# codesign, csreq, csrutil, killall). Nothing here touches a real TCC database.
#   sh test-grants.sh <repo root> <tmp dir>
set -eu
R=$1
T=$2/grants-test
rm -rf "$T"; mkdir -p "$T/bin"
G="$R/src/wsm-guest-agent/grants/wsm-grants.sh"
export WSM_GRANTS_TEST_PATH="$R/tests/guest/mock"
export MOCK_LOG="$T/mock.log"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
q() { "$R/tests/guest/mock/sqlite3" "$T/TCC.db" "$1"; }

printf 'signed:com.wsm.winshot\n' > "$T/bin/wsm_winshot"
printf 'signed:com.wsm.notify\n' > "$T/bin/wsm_notify"
printf 'not signed\n' > "$T/bin/unsigned"
cat > "$T/grants.conf" <<CONF
# test list
system | kTCCServiceScreenCapture        | path | $T/bin/wsm_winshot
system | kTCCServiceAccessibility        | path | $T/bin/wsm_winshot
system | kTCCServiceSystemPolicyAllFiles | path | $T/bin/wsm_notify
CONF
python3 -I "$R/tests/guest/make_tcc_db.py" "$T/TCC.db"
args="--tcc-db $T/TCC.db --conf $T/grants.conf --state-dir $T/state"

# SIP on: the database is read-only, nothing may change.
# shellcheck disable=SC2086
refuse "grant refused while read-only" env MOCK_READONLY="$T/TCC.db" sh "$G" --grant $args
expect "nothing inserted" [ "$(q "SELECT count(*) FROM access;")" = 1 ]
# shellcheck disable=SC2086
out=$(env MOCK_READONLY="$T/TCC.db" MOCK_SIP=enabled sh "$G" --grant $args 2>&1 || true)
case "$out" in *"SIP filesystem protection is on"*) echo "ok - explains SIP" ;; *) echo "not ok - message: $out"; fail=1 ;; esac

# Dry run prints SQL derived from the schema, changes nothing.
# shellcheck disable=SC2086
out=$(MOCK_SIP=fsoff sh "$G" --grant --dry-run $args)
case "$out" in *"INSERT OR REPLACE INTO access (service, client, client_type, auth_value, auth_reason, auth_version, csreq, policy_id, indirect_object_identifier_type, indirect_object_identifier, indirect_object_code_identity, flags, last_modified, pid, pid_version, boot_uuid, last_reminded)"*) echo "ok - dry run shows schema-derived INSERT" ;; *) echo "not ok - dry run: $out"; fail=1 ;; esac
expect "dry run changed nothing" [ "$(q "SELECT count(*) FROM access;")" = 1 ]
expect "dry run made no backup" [ ! -d "$T/state" ]

# Grant.
# shellcheck disable=SC2086
expect "grant" env MOCK_SIP=fsoff sh "$G" --grant $args
expect "3 rows granted (auth_value 2, reason 4)" [ "$(q "SELECT count(*) FROM access WHERE auth_value=2 AND auth_reason=4 AND auth_version=1 AND client_type=1;")" = 3 ]
csreq=$(q "SELECT hex(csreq) FROM access WHERE service='kTCCServiceAccessibility';")
expect "csreq is the compiled designated requirement" [ "$(printf '%s' "$csreq" | cut -c1-8)" = FADE0C00 ]
expect "csreq names the identifier" sh -c "printf '%s' '$csreq' | grep -q $(printf 'com.wsm.winshot' | od -An -tx1 | tr -d ' \n' | tr a-f A-F)"
expect "user's own grant kept" [ "$(q "SELECT count(*) FROM access WHERE client='com.apple.Terminal';")" = 1 ]
expect "original backed up" sh -c "ls '$T'/state/TCC-*.orig.db >/dev/null"
expect "applied list written" [ "$(wc -l < "$T/state/applied" | tr -d ' ')" = 3 ]
# Idempotent.
# shellcheck disable=SC2086
expect "grant again" env MOCK_SIP=fsoff sh "$G" --grant $args
expect "still 4 rows" [ "$(q "SELECT count(*) FROM access;")" = 4 ]
expect "applied list not duplicated" [ "$(wc -l < "$T/state/applied" | tr -d ' ')" = 3 ]
# shellcheck disable=SC2086
out=$(sh "$G" --status $args)
case "$out" in *"kTCCServiceSystemPolicyAllFiles $T/bin/wsm_notify: granted"*) echo "ok - status shows grants" ;; *) echo "not ok - status: $out"; fail=1 ;; esac

# Unsigned client refused (unless --allow-unsigned).
printf 'system | kTCCServicePostEvent | path | %s\n' "$T/bin/unsigned" > "$T/unsigned.conf"
refuse "unsigned client refused" sh "$G" --grant --tcc-db "$T/TCC.db" --conf "$T/unsigned.conf" --state-dir "$T/state2"
printf "system | kTCCServicePostEvent | path | %s\n" "$T/bin/not-there" > "$T/missing.conf"
refuse "missing client refused" sh "$G" --grant --tcc-db "$T/TCC.db" --conf "$T/missing.conf" --state-dir "$T/state2"

# Revoke removes exactly what was added.
# shellcheck disable=SC2086
expect "revoke dry run" sh "$G" --revoke --dry-run $args
expect "dry run kept rows" [ "$(q "SELECT count(*) FROM access;")" = 4 ]
# shellcheck disable=SC2086
expect "revoke" sh "$G" --revoke $args
expect "only the user's grant left" [ "$(q "SELECT client FROM access;")" = com.apple.Terminal ]

# Restore from the backup taken before the first grant.
# shellcheck disable=SC2086
sh "$G" --grant $args >/dev/null
q "DELETE FROM access WHERE client='com.apple.Terminal';"
# shellcheck disable=SC2086
expect "restore backup" sh "$G" --restore-backup $args
expect "back to the original rows" [ "$(q "SELECT group_concat(client) FROM access;")" = com.apple.Terminal ]

# A schema with an unknown required column is refused, untouched.
python3 -I "$R/tests/guest/make_tcc_db.py" "$T/future.db" --future
refuse "unknown schema refused" sh "$G" --grant --tcc-db "$T/future.db" --conf "$T/grants.conf" --state-dir "$T/state3"
expect "future db untouched" [ "$("$R/tests/guest/mock/sqlite3" "$T/future.db" "SELECT count(*) FROM access;")" = 0 ]
# The shipped list: ONE client, wsm-agent, with the four services (docs/unattended-grants.md).
SHIPPED="$R/src/wsm-guest-agent/grants/grants.conf"
clients=$(grep -v '^[[:space:]]*#' "$SHIPPED" | awk -F'|' 'NF>=4 {gsub(/ /, "", $4); print $4}' | sort -u)
expect "grants.conf has one client" [ "$clients" = /Users/wsm/bin/wsm-agent ]
svc=$(grep -v '^[[:space:]]*#' "$SHIPPED" | awk -F'|' 'NF>=4 {gsub(/ /, "", $2); print $2}' | sort | tr '\n' ' ')
expect "grants.conf services" [ "$svc" = "kTCCServiceAccessibility kTCCServicePostEvent kTCCServiceScreenCapture kTCCServiceSystemPolicyAllFiles " ]
# ... and it grants all four to the one path, with one csreq (the mocked codesign knows com.wsm.agent).
printf 'signed:com.wsm.agent\n' > "$T/bin/wsm-agent"
sed "s#/Users/wsm/bin/wsm-agent#$T/bin/wsm-agent#" "$SHIPPED" > "$T/agent.conf"
python3 -I "$R/tests/guest/make_tcc_db.py" "$T/agent.db"
expect "grant the shipped list" env MOCK_SIP=fsoff sh "$G" --grant --tcc-db "$T/agent.db" --conf "$T/agent.conf" --state-dir "$T/state-agent"
aq() { "$R/tests/guest/mock/sqlite3" "$T/agent.db" "$1"; }
expect "4 rows, one client" [ "$(aq "SELECT count(*) FROM access WHERE client='$T/bin/wsm-agent' AND auth_value=2;")" = 4 ]
expect "one csreq for all of them" [ "$(aq "SELECT count(DISTINCT hex(csreq)) FROM access WHERE client='$T/bin/wsm-agent';")" = 1 ]
acs=$(aq "SELECT hex(csreq) FROM access WHERE service='kTCCServiceScreenCapture';")
expect "csreq names com.wsm.agent" sh -c "printf '%s' '$acs' | grep -q $(printf 'com.wsm.agent' | od -An -tx1 | tr -d ' \n' | tr a-f A-F)"
exit $fail
