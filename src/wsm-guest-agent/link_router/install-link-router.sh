#!/bin/sh
# Makes "WSM Link Router.app" the Mac's default app for web, mail and phone links, and undoes it.
# Run as the runtime user (wsm) in the guest. Idempotent; --uninstall restores the previous apps.
#
#   sh install-link-router.sh --install [--from <dir>] [--plist] [--schemes "http https mailto tel"]
#   sh install-link-router.sh --status
#   sh install-link-router.sh --uninstall
#   add --dry-run to print what would change without changing anything
#
# --install copies the app to ~/Applications, registers it with LaunchServices, saves the current
# default apps to ~/Library/Application Support/WSM/link-handlers.json (the router opens "Mac"
# links with them) and makes the router the default with LSSetDefaultHandlerForURLScheme.
#
# macOS asks before the default web browser changes ("Do you want to change your default web
# browser to WSM Link Router or keep Safari?"). The change for http/https only happens when that
# dialog is answered. Unattended alternatives (docs/link-router.md):
#   --plist   write the choice straight into the LaunchServices preferences instead (no dialog);
#             it takes effect when lsd restarts, i.e. at the next login. This is what first boot
#             uses, before anyone has logged in.
#   or let the Windows host click "Use WSM Link Router" (QMP), as for other first-run dialogs.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SUPPORT=${WSM_SUPPORT_DIR:-$HOME/Library/Application Support/WSM}
APPS=${WSM_LINK_APPS_DIR:-$HOME/Applications}
APP="$APPS/WSM Link Router.app"
BIN="$APP/Contents/MacOS/WSMLinkRouter"
SELF=com.wsm.linkrouter
SAVED="$SUPPORT/link-handlers.json"
LSREGISTER=${WSM_LSREGISTER:-/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister}
LS_PLIST="$HOME/Library/Preferences/com.apple.LaunchServices/com.apple.launchservices.secure.plist"
TYPES="public.html public.xhtml"
DRY=0 ACTION="" FROM="$HERE/build" PLIST=0 SCHEMES="http https mailto tel"
while [ $# -gt 0 ]; do
    case "$1" in
        --install|--status|--uninstall) ACTION=$1; shift ;;
        --from) FROM=$2; shift 2 ;;
        --plist) PLIST=1; shift ;;
        --schemes) SCHEMES=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$ACTION" ] || { sed -n '2,23p' "$0" >&2; exit 2; }
for s in $SCHEMES; do
    case "$s" in http|https|mailto|tel) ;; *) echo "unsupported scheme: $s (the app declares http https mailto tel)" >&2; exit 2 ;; esac
done
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
log() { echo "link-router: $*"; }
die() { echo "link-router: $*" >&2; exit 1; }

# The LaunchServices calls belong in the user's GUI session (the browser dialog appears there);
# over ssh that needs WSM's NOPASSWD sudo, otherwise the call runs directly.
gui() {
    if command -v launchctl >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
        sudo -n launchctl asuser "$(id -u)" sudo -n -u "$(id -un)" "$@"
    else
        "$@"
    fi
}
current() {   # <scheme or uti>: the bundle id of today's default ("" if none)
    case "$1" in *.*) gui "$BIN" --get-role "$1" ;; *) gui "$BIN" --get-handler "$1" ;; esac 2>/dev/null | tr -d '\r' || true
}
valid_bundle() { printf '%s' "$1" | grep -Eq '^[A-Za-z0-9][A-Za-z0-9.-]{0,254}$'; }
# Keys in link-handlers.json: the scheme, or the content type with "_" for "." (plutil key paths
# split on dots; the router ignores these keys, they are only for --uninstall).
key() { printf '%s' "$1" | tr . _; }
saved_value() {   # <scheme or uti>: what link-handlers.json says ("" if nothing)
    [ -f "$SAVED" ] || return 0
    v=$(plutil -extract "$(key "$1")" raw -o - "$SAVED" 2>/dev/null || true)
    if valid_bundle "$v"; then printf '%s' "$v"; fi
}
fallback() {   # <scheme or uti>: Apple's own default
    case "$1" in mailto) echo com.apple.mail ;; tel) echo com.apple.FaceTime ;; *) echo com.apple.Safari ;; esac
}

save_handlers() {
    # Keep earlier saved values: once the router is the default, "current" is the router itself.
    tmp="$SAVED.tmp.$$"
    body=""
    for k in $SCHEMES $TYPES; do
        v=$(current "$k")
        if [ -z "$v" ] || [ "$v" = "$SELF" ] || ! valid_bundle "$v"; then v=$(saved_value "$k"); fi
        [ -n "$v" ] || continue
        body="$body${body:+,
}  \"$(key "$k")\": \"$v\""
    done
    if [ "$DRY" = 1 ]; then printf 'would write %s:\n{\n%s\n}\n' "$SAVED" "$body"; return; fi
    mkdir -p "$SUPPORT"
    printf '{\n%s\n}\n' "$body" > "$tmp"
    mv "$tmp" "$SAVED"
}

case "$ACTION" in
--status)
    if [ -x "$BIN" ]; then log "installed: $APP"; else log "not installed ($APP)"; exit 0; fi
    for k in $SCHEMES $TYPES; do
        v=$(current "$k")
        mark=""; [ "$v" = "$SELF" ] && mark=" (router)"
        log "$k -> ${v:-none}$mark; saved: $(saved_value "$k")"
    done
    if [ -f "$SUPPORT/link-rules.json" ]; then log "rules: $SUPPORT/link-rules.json"
    else log "rules: none (defaults: web and mail links go to Windows)"; fi
    ;;
--install)
    [ -x "$FROM/WSM Link Router.app/Contents/MacOS/WSMLinkRouter" ] || die "no built app in $FROM (run build-link-router.sh)"
    BIN="$FROM/WSM Link Router.app/Contents/MacOS/WSMLinkRouter"   # same binary; usable before the copy exists
    run mkdir -p "$APPS"
    if [ -d "$APP" ]; then run rm -rf "$APP"; fi
    run cp -R "$FROM/WSM Link Router.app" "$APP"
    run "$LSREGISTER" -f "$APP"
    save_handlers
    if [ "$PLIST" = 1 ]; then
        # One backup of the user's LaunchServices choices, for --uninstall; never overwritten.
        if [ -f "$LS_PLIST" ] && [ ! -f "$SUPPORT/launchservices.secure.plist.orig" ]; then
            run cp -p "$LS_PLIST" "$SUPPORT/launchservices.secure.plist.orig"
        fi
        # shellcheck disable=SC2086  # word lists on purpose
        run "$BIN" --write-ls-plist "$SELF" $SCHEMES $TYPES
        log "LaunchServices preferences written: active after the next login (or: killall lsd)"
    else
        for s in $SCHEMES; do run gui "$BIN" --set-handler "$s" "$SELF" || die "could not set the $s handler"; done
        for t in $TYPES; do run gui "$BIN" --set-role "$t" "$SELF" || log "could not set the $t viewer (non fatal)"; done
        case " $SCHEMES " in *" http "*|*" https "*)
            log "macOS now asks in the Mac whether to change the default web browser: answer \"Use WSM Link Router\"" ;;
        esac
    fi
    [ -f "$SUPPORT/link-rules.json" ] || [ "$DRY" = 1 ] || cp "$HERE/link-rules.example.json" "$SUPPORT/link-rules.json"
    log "installed"
    ;;
--uninstall)
    if [ -x "$BIN" ]; then
        for k in $SCHEMES $TYPES; do
            v=$(saved_value "$k"); [ -n "$v" ] || v=$(fallback "$k")
            [ "$(current "$k")" = "$SELF" ] || continue      # the user already chose something else
            case "$k" in
                *.*) run gui "$BIN" --set-role "$k" "$v" || log "could not restore the $k viewer" ;;
                *) run gui "$BIN" --set-handler "$k" "$v" || log "could not restore the $k handler" ;;
            esac
        done
        if [ "$PLIST" = 1 ]; then
            # shellcheck disable=SC2086
            for k in $SCHEMES $TYPES; do
                v=$(saved_value "$k"); [ -n "$v" ] || v=$(fallback "$k")
                run "$BIN" --write-ls-plist "$v" "$k"
            done
        fi
        run "$LSREGISTER" -u "$APP" || true
        run rm -rf "$APP"
    fi
    # link-handlers.json and link-rules.json stay (harmless, and they keep the user's rules).
    log "uninstalled"
    ;;
esac
