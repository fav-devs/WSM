#!/bin/sh
# Unattended TCC grants for WSM's guest helpers (Screen Recording, Accessibility, Post Event,
# Full Disk Access), written straight into the TCC database. See docs/unattended-grants.md.
#
# macOS protects TCC.db with SIP: this only works while SIP's filesystem protection is off, which
# WSM arranges for one boot through OpenCore (wsm-sip.sh --relax), then restores (wsm-sip.sh
# --restore). The grants stay after SIP is back on: they are ordinary rows of the database.
#
# Run as root in the guest:   sudo -n sh wsm-grants.sh <mode> [options]
#   --status           SIP state, whether TCC.db is writable, current rows for WSM's clients (default)
#   --grant            insert/replace the rows listed in grants.conf (backs TCC.db up first)
#   --revoke           delete exactly the rows this script inserted (or those in grants.conf)
#   --restore-backup   put back the TCC.db copy taken before the first --grant
#   --verify           start each helper once as a LaunchAgent and report what TCC answers it
# Options:
#   --dry-run          print the SQL and commands, change nothing
#   --conf <file>      grants list (default: grants.conf next to this script)
#   --tcc-db <path>    use this database for every row (tests; also skips root and tccd restart)
#   --state-dir <dir>  backups + applied list (default /Library/WSM/grants)
#   --no-restart       do not restart tccd afterwards
#   --allow-unsigned   accept clients without a code signature (csreq NULL; not recommended)
# Exit codes: 0 ok, 2 usage, 3 not root, 4 TCC.db not writable (SIP on), 5 schema not understood,
#             6 a client is missing or unsigned, 7 verification failed.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SYSTEM_DB="/Library/Application Support/com.apple.TCC/TCC.db"
CONF="$HERE/grants.conf"
STATE_DIR=/Library/WSM/grants
MODE=--status DRY=0 RESTART=1 TEST_DB="" ALLOW_UNSIGNED=0
while [ $# -gt 0 ]; do
    case "$1" in
        --status|--grant|--revoke|--restore-backup|--verify) MODE=$1; shift ;;
        --dry-run) DRY=1; shift ;;
        --conf) CONF=$2; shift 2 ;;
        --tcc-db) TEST_DB=$2; shift 2 ;;
        --state-dir) STATE_DIR=$2; shift 2 ;;
        --no-restart) RESTART=0; shift ;;
        --allow-unsigned) ALLOW_UNSIGNED=1; shift ;;
        -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
        *) echo "wsm-grants: unknown argument $1" >&2; exit 2 ;;
    esac
done
# A fixed PATH for a script that runs as root; tests (--tcc-db) may put mocks in front.
if [ -n "$TEST_DB" ] && [ -n "${WSM_GRANTS_TEST_PATH:-}" ]; then
    PATH="$WSM_GRANTS_TEST_PATH:/usr/bin:/bin:/usr/sbin:/sbin"
else
    PATH=/usr/bin:/bin:/usr/sbin:/sbin
fi
export PATH
[ -n "$TEST_DB" ] && RESTART=0

log() { echo "wsm-grants: $*"; }
die() { code=$1; shift; echo "wsm-grants: $*" >&2; exit "$code"; }
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
sq() { printf "%s" "$1" | sed "s/'/''/g"; }     # SQL string literal body
sql() { sqlite3 -batch -bail -noheader -separator '|' "$1" "$2"; }

if [ -z "$TEST_DB" ] && [ "$(id -u)" != 0 ] && [ "$MODE" != --status ]; then
    die 3 "run as root (sudo -n sh $0 $MODE)"
fi
[ -f "$CONF" ] || die 2 "no grants list at $CONF"

console_user() { stat -f %Su /dev/console 2>/dev/null || echo wsm; }
user_home() { dscl . -read "/Users/$1" NFSHomeDirectory 2>/dev/null | sed 's/^NFSHomeDirectory: //' || echo "/Users/$1"; }

db_for() {   # <system|user> -> database path
    if [ -n "$TEST_DB" ]; then echo "$TEST_DB"; return; fi
    case "$1" in
        system) echo "$SYSTEM_DB" ;;
        user) echo "$(user_home "$(console_user)")/Library/Application Support/com.apple.TCC/TCC.db" ;;
        *) die 2 "grants.conf: db must be system or user, not '$1'" ;;
    esac
}

# Prints "db|service|type|client|code" for each grant (fields trimmed).
grants() {
    sed -e 's/#.*//' "$CONF" | awk -F'|' 'NF >= 4 {
        for (i = 1; i <= NF; i++) { gsub(/^[ \t]+|[ \t]+$/, "", $i) }
        code = (NF >= 5 && $5 != "") ? $5 : $4
        print $1 "|" $2 "|" $3 "|" $4 "|" code }'
}

sip_status() {
    out=$(csrutil status 2>/dev/null || true)
    case "$out" in
        *"Filesystem Protections: disabled"*) echo "custom (filesystem protection off)" ;;
        *"status: disabled"*) echo disabled ;;
        *"status: enabled"*) echo enabled ;;
        *"unknown"*|*"Custom Configuration"*) echo "custom (filesystem protection on)" ;;
        *) echo unknown ;;
    esac
}

writable() {   # <db>: can we really write? (the real test, whatever csrutil says)
    [ -f "$1" ] || return 1
    # A schema change inside a transaction that is rolled back: needs write access, leaves nothing.
    sql "$1" "BEGIN IMMEDIATE; CREATE TABLE wsm_write_probe (x); DROP TABLE wsm_write_probe; ROLLBACK;" >/dev/null 2>&1
}

# Designated requirement of a signed file, compiled to the binary blob TCC stores, as hex.
csreq_hex() {   # <code path>
    req=$(codesign -d -r- "$1" 2>&1 | sed -n 's/^designated => //p' | head -n 1)
    [ -n "$req" ] || return 1
    tmp=$(mktemp /tmp/wsm-csreq.XXXXXX)
    if ! printf '%s\n' "$req" | csreq -r- -b "$tmp" >/dev/null 2>&1; then rm -f "$tmp"; return 1; fi
    od -An -v -tx1 "$tmp" | tr -d ' \n'
    rm -f "$tmp"
}

# Builds the INSERT for one grant from the access table's actual columns (PRAGMA table_info), so a
# schema change is either handled (unknown optional columns get their defaults) or refused.
insert_sql() {   # <db> <service> <client_type 0|1> <client> <csreq hex or empty>
    info=$(sql "$1" "PRAGMA table_info(access);") || return 5
    [ -n "$info" ] || { echo "no access table" >&2; return 5; }
    cols="" vals="" have=""
    old_ifs=$IFS
    IFS='
'
    for row in $info; do
        IFS='|' read -r _cid name _type notnull dflt _pk <<ROW
$row
ROW
        case "$name" in
            service) v="'$(sq "$2")'" ;;
            client) v="'$(sq "$4")'" ;;
            client_type) v=$3 ;;
            auth_value) v=2 ;;                       # allowed
            auth_reason) v=4 ;;                      # system set
            auth_version) v=1 ;;
            csreq) if [ -n "$5" ]; then v="X'$5'"; else v=NULL; fi ;;
            policy_id|indirect_object_code_identity|pid|pid_version) v=NULL ;;
            indirect_object_identifier_type|flags|last_reminded) v=0 ;;
            indirect_object_identifier|boot_uuid) v="'UNUSED'" ;;
            last_modified) v="CAST(strftime('%s','now') AS INTEGER)" ;;
            *)
                if [ "$notnull" = 1 ] && [ -z "$dflt" ]; then
                    IFS=$old_ifs
                    echo "unknown required column '$name' in access: schema changed, refusing" >&2
                    return 5
                fi
                continue ;;
        esac
        cols="$cols${cols:+, }$name"; vals="$vals${vals:+, }$v"; have="$have $name "
    done
    IFS=$old_ifs
    for need in service client client_type auth_value auth_reason auth_version; do
        case "$have" in *" $need "*) ;; *) echo "access has no '$need' column: refusing" >&2; return 5 ;; esac
    done
    echo "INSERT OR REPLACE INTO access ($cols) VALUES ($vals);"
}

backup() {   # <db>: consistent copies (sqlite .backup, WAL included); the first one is kept forever
    [ "$DRY" = 1 ] && { echo "would back up $1 to $STATE_DIR"; return 0; }
    mkdir -p "$STATE_DIR"; chmod 700 "$STATE_DIR"
    tag=$(printf %s "$1" | cksum | cut -d' ' -f1)
    [ -f "$STATE_DIR/TCC-$tag.orig.db" ] || sql "$1" ".backup '$(sq "$STATE_DIR/TCC-$tag.orig.db")'"
    printf '%s\n' "$1" > "$STATE_DIR/TCC-$tag.path"
    sql "$1" ".backup '$(sq "$STATE_DIR/TCC-$tag.$(date +%s).db")'"
    # Keep the five newest timestamped copies (the .orig copy is never pruned).
    copies=$(find "$STATE_DIR" -name "TCC-$tag.[0-9]*.db" | sort)
    n=$(printf '%s\n' "$copies" | sed '/^$/d' | wc -l)
    printf '%s\n' "$copies" | awk -v n="$n" 'NR <= n - 5' | while IFS= read -r old; do rm -f "$old"; done
}

restart_tccd() {
    [ "$RESTART" = 1 ] || return 0
    # launchd restarts tccd (system and per-user) on demand; the new rows are read on the next check.
    run killall tccd 2>/dev/null || true
}

applied_file() { echo "$STATE_DIR/applied"; }

do_status() {
    log "SIP: $(sip_status)"
    for which in system user; do
        db=$(db_for "$which")
        if [ ! -f "$db" ]; then log "$which TCC.db: missing ($db)"; continue; fi
        if writable "$db"; then w=writable; else w="read-only (SIP or Full Disk Access)"; fi
        log "$which TCC.db: $w"
        [ -n "$TEST_DB" ] && break
    done
    grants | while IFS='|' read -r which svc type client _code; do
        db=$(db_for "$which")
        t=1; [ "$type" = bundle ] && t=0
        row=$(sql "$db" "SELECT auth_value, auth_reason FROM access WHERE service='$(sq "$svc")' AND client='$(sq "$client")' AND client_type=$t;" 2>/dev/null || echo "unreadable")
        case "$row" in 2\|*) s=granted ;; "") s="no row" ;; unreadable) s="cannot read (needs root/FDA)" ;; *) s="auth_value ${row%%|*}" ;; esac
        log "  $svc $client: $s"
    done
}

do_grant() {
    work=$(mktemp -d /tmp/wsm-grants.XXXXXX)
    trap 'rm -rf "$work"' EXIT
    grants > "$work/list"
    : > "$work/sql"; : > "$work/dbs"
    # Plain redirected loops (no pipelines), so die() really stops the script.
    while IFS='|' read -r which svc type client code; do
        db=$(db_for "$which")
        case "$type" in path) t=1 ;; bundle) t=0 ;; *) die 2 "grants.conf: client_type must be path or bundle" ;; esac
        [ -e "$code" ] || die 6 "$code does not exist (install the helper first)"
        hex=$(csreq_hex "$code" || true)
        if [ -z "$hex" ] && [ "$ALLOW_UNSIGNED" != 1 ]; then
            die 6 "$code has no code signature (sign it: grants/wsm-sign-file.sh) or pass --allow-unsigned"
        fi
        s=$(insert_sql "$db" "$svc" "$t" "$client" "$hex") || exit 5
        printf '%s\t%s\n' "$db" "$s" >> "$work/sql"
        grep -qxF "$db" "$work/dbs" || printf '%s\n' "$db" >> "$work/dbs"
    done < "$work/list"
    # Every database must be writable before anything is changed.
    while IFS= read -r db; do
        [ -f "$db" ] || die 4 "$db does not exist"
        writable "$db" || die 4 "$db is not writable: SIP filesystem protection is on (SIP: $(sip_status)). See docs/unattended-grants.md (wsm-sip.sh --relax, reboot, then run this again)"
        backup "$db"
    done < "$work/dbs"
    while IFS='	' read -r db s; do
        if [ "$DRY" = 1 ]; then echo "would execute on $db: $s"; continue; fi
        sql "$db" "BEGIN IMMEDIATE; $s COMMIT;" || die 4 "write to $db failed"
    done < "$work/sql"
    if [ "$DRY" != 1 ]; then
        mkdir -p "$STATE_DIR"
        cut -d'|' -f1-4 "$work/list" > "$work/applied"
        while IFS= read -r g; do
            grep -qxF "$g" "$(applied_file)" 2>/dev/null || printf '%s\n' "$g" >> "$(applied_file)"
        done < "$work/applied"
    fi
    restart_tccd
    log "granted $(wc -l < "$work/list" | tr -d ' ') row(s)$( [ "$DRY" = 1 ] && echo ' (dry run)')"
}

do_revoke() {
    src=$(applied_file)
    [ -f "$src" ] || { log "nothing recorded as applied; revoking the rows listed in $CONF"; src=$CONF; }
    list=$(mktemp /tmp/wsm-revoke.XXXXXX)
    trap 'rm -f "$list"' EXIT
    sed -e 's/#.*//' "$src" | awk -F'|' 'NF >= 4 { for (i = 1; i <= NF; i++) gsub(/^[ \t]+|[ \t]+$/, "", $i); print $1 "|" $2 "|" $3 "|" $4 }' > "$list"
    while IFS='|' read -r which svc type client; do
        db=$(db_for "$which")
        t=1; [ "$type" = bundle ] && t=0
        s="DELETE FROM access WHERE service='$(sq "$svc")' AND client='$(sq "$client")' AND client_type=$t;"
        if [ "$DRY" = 1 ]; then echo "would execute on $db: $s"; continue; fi
        writable "$db" || die 4 "$db is not writable (SIP on). Revoke in System Settings > Privacy & Security, or relax SIP first"
        sql "$db" "$s" || die 4 "delete in $db failed"
    done < "$list"
    [ "$DRY" = 1 ] || rm -f "$(applied_file)"
    restart_tccd
    log "revoked$( [ "$DRY" = 1 ] && echo ' (dry run)')"
}

do_restore_backup() {
    found=0
    for p in "$STATE_DIR"/TCC-*.path; do
        [ -f "$p" ] || continue
        db=$(cat "$p"); orig="${p%.path}.orig.db"
        [ -f "$orig" ] || continue
        found=1
        writable "$db" || die 4 "$db is not writable (SIP on)"
        if [ "$DRY" = 1 ]; then echo "would restore $db from $orig"; continue; fi
        sql "$db" ".restore '$(sq "$orig")'"
        log "restored $db"
    done
    [ "$found" = 1 ] || die 2 "no backup in $STATE_DIR"
    restart_tccd
}

# Starts <binary> <args> once as a LaunchAgent of the console user (TCC attributes a launchd job to
# the binary itself; over ssh it would be attributed to sshd and always be denied) and prints its
# output.
run_as_agent() {
    user=$(console_user); uid=$(id -u "$user")
    label="com.wsm.grantcheck.$$"
    plist="/tmp/$label.plist"; out="/tmp/$label.out"
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">'
        echo "<plist version=\"1.0\"><dict><key>Label</key><string>$label</string><key>ProgramArguments</key><array>"
        for a in "$@"; do printf '<string>%s</string>' "$a"; done
        echo "</array><key>LimitLoadToSessionType</key><string>Aqua</string><key>RunAtLoad</key><true/>"
        echo "<key>StandardOutPath</key><string>$out</string><key>StandardErrorPath</key><string>$out</string></dict></plist>"
    } > "$plist"
    chown "$user" "$plist"; rm -f "$out"
    launchctl bootstrap "gui/$uid" "$plist" 2>/dev/null || { echo "(could not start in gui/$uid)"; rm -f "$plist"; return 1; }
    i=0; while [ $i -lt 20 ] && ! [ -s "$out" ]; do sleep 0.5; i=$((i + 1)); done
    sleep 1
    launchctl bootout "gui/$uid/$label" 2>/dev/null || true
    cat "$out" 2>/dev/null; rm -f "$plist" "$out"
}

do_verify() {
    rc=0
    # One executable holds every permission: wsm-agent <mode> (the old wsm_winshot / wsm_notify when only those exist).
    AGENT=/Users/wsm/bin/wsm-agent
    if [ -x "$AGENT" ]; then W="$AGENT winshot"; N="$AGENT notify"
    else W=/Users/wsm/bin/wsm_winshot; N=/Users/wsm/bin/wsm_notify; fi
    if [ -x "${W%% *}" ]; then
        # shellcheck disable=SC2086  # W is "<binary> <mode>": words on purpose
        o=$(run_as_agent $W check || true)
        log "winshot check: $(echo "$o" | tr '\n' ' ')"
        case "$o" in *denied*|"") rc=7 ;; esac
        if [ -x "$AGENT" ]; then
            o=$(run_as_agent "$AGENT" self-check || true)
            log "wsm-agent self-check: $(echo "$o" | tr '\n' ' ')"
            case "$o" in *denied*|"") rc=7 ;; esac
        fi
    fi
    if [ -x "${N%% *}" ]; then
        # shellcheck disable=SC2086
        o=$(run_as_agent $N check || true)
        log "notify check: $(echo "$o" | tr '\n' ' ')"
        case "$o" in *db=ok*) ;; *) rc=7 ;; esac
    fi
    if [ "$rc" = 0 ]; then log "verified"; else log "verification failed (see above)"; fi
    return "$rc"
}

case "$MODE" in
    --status) do_status ;;
    --grant) do_grant ;;
    --revoke) do_revoke ;;
    --restore-backup) do_restore_backup ;;
    --verify) do_verify ;;
esac
