#!/bin/sh
# wsm-guest-config.sh (wsm.toml [guest]) with mocks for xcode-select, softwareupdate, brew, defaults, launchctl, sudo:
# check reports what is missing, apply puts it in place, a second apply changes nothing, bad lines are refused.
#   sh test-guest-config.sh <repo root> <tmp dir>
set -eu
ROOT=$1
T=$2/guest-config-test
rm -rf "$T"; mkdir -p "$T/home" "$T/state" "$T/defaults" "$T/brew/formula" "$T/bin"
cp "$ROOT"/tests/guest/mock-apps/* "$T/bin/"
# The Homebrew installer (served by mock curl): makes brew appear where the script looks for it.
mkdir -p "$T/web"
# shellcheck disable=SC2016  # expanded when the installer runs
printf '#!/bin/sh\nmkdir -p "$(dirname "$WSM_BREW")"; cp "%s/bin/brew" "$WSM_BREW"\n' "$T" > "$T/web/brew.test_install.sh"
chmod +x "$T/bin"/*
export HOME="$T/home" PATH="$T/bin:$PATH" MOCK_STATE="$T/state" MOCK_LOG="$T/log" MOCK_DEFAULTS="$T/defaults" MOCK_BREW="$T/brew"
export MOCK_WEB="$T/web" WSM_BREW_INSTALL_URL=https://brew.test/install.sh WSM_BREW="$T/brewhome/bin/brew" WSM_PROVISION_DIR="$T/home/provision" WSM_AGENTS_DIR="$T/home/LaunchAgents"
S="$ROOT/src/wsm-guest/agent/wsm-guest-config.sh"
SH=${WSM_TEST_SH:-sh}   # zsh --emulate sh: what macOS runs as /bin/sh
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
# shellcheck disable=SC2317,SC2329  # called through expect
has() { printf '%s\n' "$1" | grep -q -- "$2"; }
b64() { printf '%s' "$1" | base64 | tr -d '\n'; }
states() { printf '%s\n' "$1" | sed -n 's/^RESULT [0-9]* \([a-z]*\) .*/\1/p' | tr '\n' ' '; }
msg() { printf '%s\n' "$1" | sed -n "s/^RESULT $2 [a-z]* //p" | base64 --decode; }

# shellcheck disable=SC2016  # expanded by the script, in the guest
script='echo hello > "$HOME/ran.txt"'
sum=$(printf '%s' "$script" | sha256sum | cut -d' ' -f1)
ops="CLT
HOMEBREW
FORMULA jq
DEFAULTS $(b64 com.apple.dock) $(b64 autohide) bool $(b64 true) 0
DEFAULTS $(b64 'com.example app') $(b64 Size) int $(b64 48) 1
AGENT com.me.sync 1 0 $(b64 "/usr/local/bin/sync
--dir=a&b <x>")
SCRIPT setup once $sum $(b64 "$script")"

out=$(printf '%s\n' "$ops" | $SH "$S" check) || true
expect "check: everything is missing" [ "$(states "$out")" = "need need need need need need need " ]
expect "check changes nothing" [ ! -e "$T/defaults/log" ] && [ ! -e "$T/home/ran.txt" ] && [ ! -e "$WSM_BREW" ]

out=$(printf '%s\n' "$ops" | $SH "$S" apply) || true
expect "apply: all ok" [ "$(states "$out")" = "ok ok ok ok ok ok ok " ]
expect "CLT installed by label" grep -q "softwareupdate -i Command Line Tools for Xcode-16.0" "$T/log"
expect "CLT marker removed" [ ! -e /tmp/.com.apple.dt.CommandLineTools.installondemand.in-progress ]
expect "brew installed" [ -x "$WSM_BREW" ]
expect "formula installed" [ -f "$T/brew/formula/jq" ]
expect "dock autohide written" [ "$(cat "$T/defaults/com.apple.dock/autohide")" = 1 ]
expect "current host value" [ "$(cat "$T/defaults/com.example app.host/Size")" = 48 ]
expect "agent plist" grep -q "<string>--dir=a&amp;b &lt;x&gt;</string>" "$WSM_AGENTS_DIR/com.me.sync.plist"
expect "agent loaded" grep -q "launchctl bootstrap gui/" "$T/log"
expect "script ran" [ "$(cat "$T/home/ran.txt")" = hello ]
expect "script marker" [ -f "$WSM_PROVISION_DIR/setup.$sum" ]
expect "STAGE lines for slow steps" has "$out" "^STAGE Installing the Command Line Tools"

: > "$T/defaults/log"; rm -f "$T/home/ran.txt"
out=$(printf '%s\n' "$ops" | $SH "$S" check) || true
expect "check after apply: all ok" [ "$(states "$out")" = "ok ok ok ok ok ok ok " ]
out=$(printf '%s\n' "$ops" | $SH "$S" apply)
expect "second apply: nothing written" [ ! -s "$T/defaults/log" ] && [ ! -e "$T/home/ran.txt" ]

# A changed script runs again (once per text); "always" runs every time.
# shellcheck disable=SC2016
script2='echo two > "$HOME/ran.txt"'
sum2=$(printf '%s' "$script2" | sha256sum | cut -d' ' -f1)
out=$(printf 'SCRIPT setup once %s %s\nSCRIPT tick always %s %s\n' "$sum2" "$(b64 "$script2")" "$sum2" "$(b64 "$script2")" | $SH "$S" apply)
expect "changed script ran" [ "$(cat "$T/home/ran.txt")" = two ]
expect "old marker replaced" [ ! -e "$WSM_PROVISION_DIR/setup.$sum" ] && [ -f "$WSM_PROVISION_DIR/setup.$sum2" ]
out=$(printf 'SCRIPT tick always %s %s\n' "$sum2" "$(b64 "$script2")" | $SH "$S" check)
expect "always: check says need" [ "$(states "$out")" = "need " ]

# Failures are reported per line, the rest still runs, exit status 1.
bad='exit 3'
badsum=$(printf '%s' "$bad" | sha256sum | cut -d' ' -f1)
set +e
out=$(printf 'FORMULA broken\nFORMULA ok;rm\nDEFAULTS %s %s bool %s 0\nAGENT com.apple.evil 1 0 %s\nSCRIPT bad once %s %s\nBOGUS\nFORMULA jq\n' \
      "$(b64 '-evil')" "$(b64 k)" "$(b64 true)" "$(b64 /bin/true)" "$badsum" "$(b64 "$bad")" | $SH "$S" apply)
rc=$?
set -e
expect "failures reported, later lines still run" [ "$(states "$out")" = "fail fail fail fail fail fail ok " ]
expect "exit status 1" [ "$rc" = 1 ]
expect "script failure names the log" has "$(msg "$out" 4)" "exit status 3"
expect "no glob expansion of input" has "$(printf 'FORMULA *\n' | $SH "$S" check)" "RESULT 0 fail"
set +e; $SH "$S" frobnicate </dev/null >/dev/null 2>&1; rc=$?; set -e
expect "bad mode: usage" [ "$rc" = 2 ]

# sudo refuses (no passwordless sudo): CLT fails cleanly.
rm -f "$T/state/clt"
set +e; out=$(printf 'CLT\n' | MOCK_NO_SUDO=1 $SH "$S" apply); set -e
expect "CLT without sudo fails" [ "$(states "$out")" = "fail " ]

[ "$fail" = 0 ] && echo "guest config: all passed"
exit "$fail"
