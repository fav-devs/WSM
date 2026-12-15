#!/bin/sh
# wsm.toml [guest] inside macOS (docs/wsmfile.md). Runs as the Mac user; sudo -n only where macOS needs root.
#
#   wsm-guest-config.sh check|apply  < ops
#
# One operation per input line (written by wsmd from wsm.toml, see wsm/wsmfile/plan.hpp guest_ops):
#   CLT                                              Command Line Tools installed
#   HOMEBREW                                         Homebrew installed
#   FORMULA <name>                                   brew formula installed
#   DEFAULTS <b64 domain> <b64 key> <type> <b64 value> <0|1 current host>
#   AGENT <label> <0|1 run at load> <0|1 keep alive> <b64 program, arguments joined by newlines>
#   SCRIPT <name> <once|always> <sha256 of the text> <b64 text>
# Output, one line per operation in order:   RESULT <index> <ok|need|fail> <b64 message>
#   check: ok = already in place, need = apply would change it.   apply: ok = in place now, fail = it could not.
# Progress lines: STAGE <text>. Exit status: 0, or 1 when any operation failed, 2 for bad usage.
# Every operation checks first, so apply is safe to repeat. Text from the line is never pasted into a command line.
set -u
set -f   # input fields are never globbed
mode=${1:-}
case "$mode" in check|apply) ;; *) echo "usage: wsm-guest-config.sh check|apply < ops" >&2; exit 2 ;; esac

PROVISION_DIR=${WSM_PROVISION_DIR:-$HOME/Library/Application Support/WSM/provision}
AGENTS_DIR=${WSM_AGENTS_DIR:-$HOME/Library/LaunchAgents}
BREW_INSTALL_URL=${WSM_BREW_INSTALL_URL:-https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh}
status=0
index=0

b64d() { printf '%s' "$1" | base64 --decode 2>/dev/null; }
b64e() { printf '%s' "$1" | base64 | tr -d '\n'; }
result() { printf 'RESULT %s %s %s\n' "$index" "$1" "$(b64e "$2")"; [ "$1" = fail ] && status=1; return 0; }
stage() { printf 'STAGE %s\n' "$*"; }
word_ok() { case "$1" in ''|-*|*[!A-Za-z0-9._\ -]*) return 1 ;; esac; return 0; }
label_ok() { case "$1" in ''|-*|*[!A-Za-z0-9._-]*) return 1 ;; esac; return 0; }

find_brew() {
    if [ -n "${WSM_BREW:-}" ]; then [ -x "$WSM_BREW" ] && echo "$WSM_BREW"; return 0; fi   # tests
    for b in /usr/local/bin/brew /opt/homebrew/bin/brew; do [ -x "$b" ] && { echo "$b"; return 0; }; done
    command -v brew 2>/dev/null
}

# ------------------------------------------------------------------ Command Line Tools
op_clt() {
    if xcode-select -p >/dev/null 2>&1; then result ok "Command Line Tools are installed"; return; fi
    [ "$mode" = check ] && { result need "Command Line Tools are not installed"; return; }
    stage "Installing the Command Line Tools"
    # softwareupdate lists the tools only while this marker exists (what xcode-select --install does, without its dialog).
    flag=/tmp/.com.apple.dt.CommandLineTools.installondemand.in-progress
    touch "$flag"
    label=$(softwareupdate -l 2>/dev/null | sed -n 's/^[* ]*Label: \(Command Line Tools.*\)$/\1/p' | tail -n 1)
    if [ -z "$label" ]; then rm -f "$flag"; result fail "softwareupdate does not offer the Command Line Tools (no network?)"; return; fi
    if sudo -n softwareupdate -i "$label" >/dev/null 2>&1 && xcode-select -p >/dev/null 2>&1; then
        rm -f "$flag"; result ok "installed $label"
    else
        rm -f "$flag"; result fail "softwareupdate could not install $label"
    fi
}

# ------------------------------------------------------------------ Homebrew
op_homebrew() {
    if [ -n "$(find_brew)" ]; then result ok "Homebrew is installed"; return; fi
    [ "$mode" = check ] && { result need "Homebrew is not installed"; return; }
    stage "Installing Homebrew"
    tmp=$(mktemp "${TMPDIR:-/tmp}/wsm-brew.XXXXXX") || { result fail "no temporary file"; return; }
    if ! curl -fsSL --proto '=https' --tlsv1.2 -o "$tmp" "$BREW_INSTALL_URL"; then rm -f "$tmp"; result fail "could not download the Homebrew installer"; return; fi
    if NONINTERACTIVE=1 /bin/bash "$tmp" </dev/null >/dev/null 2>&1 && [ -n "$(find_brew)" ]; then
        rm -f "$tmp"; result ok "Homebrew installed"
    else
        rm -f "$tmp"; result fail "the Homebrew installer failed (it needs passwordless sudo and the Command Line Tools)"
    fi
}

op_formula() {
    name=$1
    case "$name" in ''|-*|*[!A-Za-z0-9@+._/-]*) result fail "bad formula name"; return ;; esac
    brew=$(find_brew)
    if [ -z "$brew" ]; then
        if [ "$mode" = check ]; then result need "Homebrew is not installed yet"; else result fail "Homebrew is not installed"; fi
        return
    fi
    if "$brew" list --formula --versions "$name" >/dev/null 2>&1; then result ok "$name is installed"; return; fi
    [ "$mode" = check ] && { result need "$name is not installed"; return; }
    stage "brew install $name"
    if HOMEBREW_NO_AUTO_UPDATE=1 "$brew" install "$name" </dev/null >/dev/null 2>&1; then result ok "installed $name"
    else result fail "brew install $name failed"; fi
}

# ------------------------------------------------------------------ defaults
same_value() {   # <type> <want> <have>
    case "$1" in
        bool)
            w=0; case "$2" in true|1|YES|yes) w=1 ;; esac
            h=0; case "$3" in true|1|YES|yes) h=1 ;; esac
            [ "$w" = "$h" ] ;;
        int|float) awk -v a="$2" -v b="$3" 'BEGIN { exit !((a + 0) == (b + 0) && b != "") }' ;;
        *) [ "$2" = "$3" ] ;;
    esac
}
op_defaults() {
    domain=$(b64d "$1"); key=$(b64d "$2"); type=$3; value=$(b64d "$4"); host=$5
    if ! word_ok "$domain" || ! word_ok "$key"; then result fail "bad defaults domain or key"; return; fi
    case "$type" in bool|int|float|string) ;; *) result fail "bad defaults type $type"; return ;; esac
    if [ "$host" = 1 ]; then set -- -currentHost; else set --; fi
    if have=$(defaults "$@" read "$domain" "$key" 2>/dev/null) && same_value "$type" "$value" "$have"; then
        result ok "$domain $key is $value"; return
    fi
    [ "$mode" = check ] && { result need "$domain $key should be $value"; return; }
    if defaults "$@" write "$domain" "$key" "-$type" "$value" >/dev/null 2>&1; then result ok "$domain $key = $value"
    else result fail "defaults write $domain $key failed"; fi
}

# ------------------------------------------------------------------ launch agents
xml_escape() { printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'; }
agent_plist() {   # <label> <run at load> <keep alive> <program text>
    printf '<?xml version="1.0" encoding="UTF-8"?>\n'
    printf '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
    printf '<plist version="1.0">\n<dict>\n\t<key>Label</key>\n\t<string>%s</string>\n\t<key>ProgramArguments</key>\n\t<array>\n' "$1"
    printf '%s\n' "$4" | while IFS= read -r arg; do printf '\t\t<string>%s</string>\n' "$(xml_escape "$arg")"; done
    printf '\t</array>\n\t<key>RunAtLoad</key>\n\t<%s/>\n\t<key>KeepAlive</key>\n\t<%s/>\n' \
        "$( [ "$2" = 1 ] && echo true || echo false)" "$( [ "$3" = 1 ] && echo true || echo false)"
    printf '\t<key>ManagedBy</key>\n\t<string>wsm.toml</string>\n</dict>\n</plist>\n'
}
op_agent() {
    label=$1; ral=$2; ka=$3; program=$(b64d "$4")
    label_ok "$label" || { result fail "bad launch agent label"; return; }
    case "$label" in com.wsm.*|com.apple.*) result fail "reserved launch agent label $label"; return ;; esac
    [ -n "$program" ] || { result fail "launch agent $label has no program"; return; }
    plist="$AGENTS_DIR/$label.plist"
    want=$(agent_plist "$label" "$ral" "$ka" "$program")
    if [ -f "$plist" ] && [ "$(cat "$plist")" = "$want" ]; then result ok "launch agent $label is in place"; return; fi
    [ "$mode" = check ] && { result need "launch agent $label will be written"; return; }
    mkdir -p "$AGENTS_DIR" || { result fail "cannot create $AGENTS_DIR"; return; }
    if ! { printf '%s\n' "$want" > "$plist.tmp" && mv -f "$plist.tmp" "$plist"; }; then result fail "cannot write $plist"; return; fi
    uid=$(id -u)
    launchctl bootout "gui/$uid/$label" >/dev/null 2>&1
    if launchctl bootstrap "gui/$uid" "$plist" >/dev/null 2>&1; then result ok "launch agent $label loaded"
    else result ok "launch agent $label written (it loads at the next login)"; fi
}

# ------------------------------------------------------------------ scripts
op_script() {
    name=$1; run=$2; sum=$3; text=$(b64d "$4")
    label_ok "$name" || { result fail "bad script name"; return; }
    case "$run" in once|always) ;; *) result fail "bad run mode $run"; return ;; esac
    case "$sum" in *[!0-9a-f]*|'') result fail "bad checksum"; return ;; esac
    marker="$PROVISION_DIR/$name.$sum"
    if [ "$run" = once ] && [ -f "$marker" ]; then result ok "script $name already ran"; return; fi
    [ "$mode" = check ] && { result need "script $name will run"; return; }
    mkdir -p "$PROVISION_DIR" || { result fail "cannot create $PROVISION_DIR"; return; }
    file=$(mktemp "${TMPDIR:-/tmp}/wsm-script.XXXXXX") || { result fail "no temporary file"; return; }
    printf '%s\n' "$text" > "$file"
    stage "Running script $name"
    log="$PROVISION_DIR/$name.log"
    if zsh "$file" </dev/null >"$log" 2>&1; then
        rm -f "$file"
        set +f; rm -f "$PROVISION_DIR/$name".*[0-9a-f] 2>/dev/null; set -f   # an older version's marker
        : > "$marker"
        result ok "script $name ran"
    else
        rc=$?; rm -f "$file"
        result fail "script $name failed with exit status $rc (log: $log)"
    fi
}

while IFS= read -r line || [ -n "$line" ]; do
    [ -n "$line" ] || continue
    # shellcheck disable=SC2086  # fields are single words by construction (base64 or checked names)
    set -- $line
    op=$1; shift
    case "$op" in
        CLT) op_clt ;;
        HOMEBREW) op_homebrew ;;
        FORMULA) if [ $# -eq 1 ]; then op_formula "$1"; else result fail "bad FORMULA line"; fi ;;
        DEFAULTS) if [ $# -eq 5 ]; then op_defaults "$@"; else result fail "bad DEFAULTS line"; fi ;;
        AGENT) if [ $# -eq 4 ]; then op_agent "$@"; else result fail "bad AGENT line"; fi ;;
        SCRIPT) if [ $# -eq 4 ]; then op_script "$@"; else result fail "bad SCRIPT line"; fi ;;
        *) result fail "unknown operation $op" ;;
    esac
    index=$((index + 1))
done
exit "$status"
