#!/bin/sh
# Installs, switches and removes the Mac -> Windows notification tap for the runtime user.
# Idempotent; every change is reversible with --uninstall. Run as the runtime user (wsm) in the
# guest, over ssh or in Terminal.
#
#   sh install-notify.sh --install [--from <dir with wsm_notify>]   copy binaries + LaunchAgent, start it
#   sh install-notify.sh --on  [--content full|title|none]           switch on (keeps other options)
#   sh install-notify.sh --off                                       switch off (tap idles, NC trimmed)
#   sh install-notify.sh --status                                    switch, agent, database access
#   sh install-notify.sh --uninstall                                 stop and remove everything
#   add --dry-run to print what would change without changing anything
#
# Full Disk Access for ~/bin/wsm_notify is still needed to read usernoted's database: see
# docs/unattended-grants.md (grants/wsm-grants.sh) or grant it in System Settings.
# ~/bin/wsm-guest-agent is installed too: the host's window reporter runs `wsm-guest-agent pump`
# to collect N/U lines and run host commands (docs/guest-host-protocol.md).
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SUPPORT="$HOME/Library/Application Support/WSM"
SWITCH="$SUPPORT/notifications"
BIN="$HOME/bin/wsm_notify"
AGENT="$HOME/bin/wsm-guest-agent"
ROUTER_APP="$HOME/Applications/WSM Link Router.app"
PLIST="$HOME/Library/LaunchAgents/com.wsm.notify.plist"
LABEL=com.wsm.notify
NC_JOB=com.apple.notificationcenterui.agent
U=$(id -u)
DRY=0 ACTION="" FROM="$HERE/build" CONTENT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --install|--on|--off|--status|--uninstall) ACTION=$1; shift ;;
        --from) FROM=$2; shift 2 ;;
        --content) CONTENT=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$ACTION" ] || { sed -n '2,18p' "$0" >&2; exit 2; }
case "$CONTENT" in ""|full|title|none) ;; *) echo "--content must be full, title or none" >&2; exit 2 ;; esac
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }

# Rewrites the switch file: first line on/off, every other line (options) kept.
write_switch() {   # <on|off>
    tmp="$SWITCH.tmp.$$"
    if [ "$DRY" = 1 ]; then echo "would write $SWITCH: $1${CONTENT:+ (content=$CONTENT)}"; return; fi
    mkdir -p "$SUPPORT"
    {
        echo "$1"
        if [ -f "$SWITCH" ]; then
            sed -n '/^[[:space:]]*[^#[:space:]]/,$p' "$SWITCH" | sed '1d' |
                { if [ -n "$CONTENT" ]; then grep -v '^[[:space:]]*content[[:space:]]*='; else cat; fi; } || true
        fi
        [ -n "$CONTENT" ] && echo "content=$CONTENT"
    } > "$tmp"
    mv "$tmp" "$SWITCH"
}

nc_on() {
    run launchctl enable "gui/$U/$NC_JOB"
    p=$(grep -l "<string>$NC_JOB</string>" /System/Library/LaunchAgents/*.plist 2>/dev/null | head -n 1 || true)
    [ -n "$p" ] && { launchctl print "gui/$U/$NC_JOB" >/dev/null 2>&1 || run launchctl bootstrap "gui/$U" "$p"; }
    return 0
}

case "$ACTION" in
--install)
    [ -x "$FROM/wsm_notify" ] || { echo "no $FROM/wsm_notify: run build-notify.sh first" >&2; exit 1; }
    run mkdir -p "$HOME/bin" "$HOME/Library/LaunchAgents"
    run cp "$FROM/wsm_notify" "$BIN.new"
    run mv "$BIN.new" "$BIN"
    if [ -x "$FROM/wsm-guest-agent" ]; then
        run cp "$FROM/wsm-guest-agent" "$AGENT.new"
        run mv "$AGENT.new" "$AGENT"
    else
        echo "warning: no $FROM/wsm-guest-agent: notifications are not sent until it is in ~/bin" >&2
    fi
    run cp "$HERE/notify/com.wsm.notify.plist" "$PLIST"
    launchctl bootout "gui/$U/$LABEL" 2>/dev/null || true
    run launchctl bootstrap "gui/$U" "$PLIST"
    echo "installed; switch is $( [ -f "$SWITCH" ] && head -n 1 "$SWITCH" || echo off). Turn it on with --on."
    ;;
--on)
    write_switch on
    nc_on
    echo "notifications on (takes effect within a second; Full Disk Access needed, see --status)"
    ;;
--off)
    write_switch off
    run launchctl disable "gui/$U/$NC_JOB"
    launchctl bootout "gui/$U/$NC_JOB" 2>/dev/null || true
    echo "notifications off"
    ;;
--status)
    echo "switch: $( [ -f "$SWITCH" ] && head -n 1 "$SWITCH" || echo 'off (no file)')"
    if launchctl print "gui/$U/$LABEL" >/dev/null 2>&1; then echo "agent: loaded"; else echo "agent: not loaded"; fi
    if [ -x "$BIN" ]; then "$BIN" check || true; else echo "database: not checked (no $BIN)"; fi
    if [ -x "$AGENT" ]; then echo "pump: $AGENT"; else echo "pump: missing ($AGENT): nothing reaches Windows"; fi
    ;;
--uninstall)
    launchctl bootout "gui/$U/$LABEL" 2>/dev/null || true
    run rm -f "$PLIST" "$BIN" "$SUPPORT/notify-state"
    # The link router's U lines also go out through the pump: keep it while the router is installed.
    if [ -d "$ROUTER_APP" ]; then echo "kept $AGENT (WSM Link Router uses it)"; else run rm -f "$AGENT"; fi
    [ -f "$SWITCH" ] && write_switch off
    echo "uninstalled (the switch file is left at 'off'; delete it to forget the options)"
    ;;
esac
