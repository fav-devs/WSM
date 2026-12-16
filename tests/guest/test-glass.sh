#!/bin/sh
# wsm-glass.sh (`wsmg glass`, the visual effects setting) and the transparency part of wsm-sim-tune.sh, with mocked
# defaults, xcrun simctl and xcode-select (tests/guest/mock-glass). HOME is a temp folder (with a space, as on a Mac).
#   sh test-glass.sh <repo root> <tmp dir>
set -eu
R=$1
T=$2/glass-test
rm -rf "$T"; mkdir -p "$T"
S="$R/src/wsm-guest/agent/wsm-glass.sh"
H="$T/my home"
DEV="$H/Library/Developer/CoreSimulator/Devices"
SET="$H/Library/Application Support/WSM/transparency"
export HOME="$H" WSM_GLASS_TEST_PATH="$R/tests/guest/mock-glass" MOCK_DEFAULTS="$T/defaults" MOCK_LOG="$T/mock.log"
unset WSM_SUPPORT_DIR WSM_SIM_DEVICES MOCK_DEFAULTS_DENY MOCK_SIM_BOOTED MOCK_SIM_BOOTING MOCK_SIM_SPAWN_FAIL MOCK_NO_XCODE MOCK_SPAWN 2>/dev/null || true
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
# shellcheck disable=SC2317,SC2329  # called through expect (SC2317 on ShellCheck before 0.10)
has() { case "$1" in *"$2"*) return 0 ;; esac; echo "  got: $1"; return 1; }
# shellcheck disable=SC2317,SC2329
rc_is() { want=$1; shift; set +e; "$@" >/dev/null 2>&1; got=$?; set -e; [ "$got" = "$want" ]; }
# shellcheck disable=SC2317,SC2329
is() { [ "$1" = "$2" ] && return 0; echo "  got: '$1', want '$2'"; return 1; }
glass() { sh "$S" "$@"; }
last() { glass "$@" | tail -n 1; }
# the value a mocked `defaults` holds: <domain file name> <key>
val() { sed -n "s/^$2=//p" "$MOCK_DEFAULTS/$1" 2>/dev/null | head -n 1; }
plist() { printf '%s' "$DEV/$1/data/Library/Preferences/com.apple.Accessibility" | tr '/ ' '__'; }
marker() { cat "$DEV/$1/data/Library/Preferences/.wsm-transparency" 2>/dev/null || echo none; }
A=11111111-1111-1111-1111-111111111111   # booted, tuned by the old sim-tune (Reduce Transparency forced on, no marker)
B=22222222-2222-2222-2222-222222222222   # shut down, booted before (has Preferences)
C=33333333-3333-3333-3333-333333333333   # created, never booted (data, no Preferences)
D=44444444-4444-4444-4444-444444444444   # no data folder at all

# Nothing yet: full, macOS unknown, no simulators.
expect "status --json, nothing set" is "$(glass status --json)" '{"setting":"full","macos":"unknown","simulators":0,"simulators_reduced":0}'
expect "status --json is one line" is "$(glass status --json | wc -l | tr -d ' ')" 1
expect "no verb is status" is "$(glass --json)" '{"setting":"full","macos":"unknown","simulators":0,"simulators_reduced":0}'
out=$(glass status)
expect "status names the setting" has "$out" "Visual effects (Liquid Glass and transparency): full"
expect "status: last line is the JSON" is "$(glass status | tail -n 1)" '{"setting":"full","macos":"unknown","simulators":0,"simulators_reduced":0}'

mkdir -p "$DEV/$A/data/Library/Preferences" "$DEV/$B/data/Library/Preferences" "$DEV/$C/data" "$DEV/$D"
: > "$DEV/$A/data/Library/Preferences/.wsm-tuned"
: > "$DEV/device_set.plist"
expect "old .wsm-tuned counts as reduced" is "$(glass status --json)" '{"setting":"full","macos":"unknown","simulators":3,"simulators_reduced":1}'
expect "status: device line" has "$(glass status)" "iOS Simulator devices: 3 (1 with reduced transparency)"

# off: setting file, macOS, booted device through simctl spawn, shut-down device in its plist.
export MOCK_SIM_BOOTED="$A"
out=$(glass off); rc=$?
expect "off: exit 0" is "$rc" 0
expect "off: JSON last" is "$(printf '%s\n' "$out" | tail -n 1)" '{"setting":"reduced","macos":"reduced","simulators":3,"simulators_reduced":2}'
expect "off: setting file says reduced" is "$(cat "$SET")" reduced
expect "off: macOS reduceTransparency 1" is "$(val com.apple.universalaccess reduceTransparency)" 1
expect "off: booted device, ReduceTransparencyEnabled via spawn" is "$(val "sim-$A-com.apple.Accessibility" ReduceTransparencyEnabled)" 1
expect "off: booted device, EnhancedBackgroundContrastEnabled via spawn" is "$(val "sim-$A-com.apple.Accessibility" EnhancedBackgroundContrastEnabled)" 1
expect "off: booted device not written on disk" is "$(val "$(plist "$A")" ReduceTransparencyEnabled)" ""
expect "off: shut-down device, plist on disk" is "$(val "$(plist "$B")" ReduceTransparencyEnabled)" 1
expect "off: shut-down device, contrast on disk" is "$(val "$(plist "$B")" EnhancedBackgroundContrastEnabled)" 1
expect "off: shut-down device not spawned" is "$(grep -c "spawn $B" "$MOCK_LOG" || true)" 0
expect "off: markers" is "$(marker "$A") $(marker "$B")" "reduced reduced"
expect "off: never-booted device untouched" [ ! -e "$DEV/$C/data/Library" ]
expect "off: reports the devices" has "$out" "glass: 2 simulator device(s) set to reduced"
expect "off: says when apps pick it up" has "$out" "reopened"
expect "Reduce Motion is not touched" is "$(grep -c ReduceMotion "$MOCK_LOG" || true)" 0
expect "reduced: status" is "$(glass status --json)" '{"setting":"reduced","macos":"reduced","simulators":3,"simulators_reduced":2}'

# on: everything back to full (both keys false).
out=$(glass on)
expect "on: JSON last" is "$(printf '%s\n' "$out" | tail -n 1)" '{"setting":"full","macos":"full","simulators":3,"simulators_reduced":0}'
expect "on: setting file says full" is "$(cat "$SET")" full
expect "on: macOS reduceTransparency 0" is "$(val com.apple.universalaccess reduceTransparency)" 0
expect "on: booted device keys false" is "$(val "sim-$A-com.apple.Accessibility" ReduceTransparencyEnabled)$(val "sim-$A-com.apple.Accessibility" EnhancedBackgroundContrastEnabled)" 00
expect "on: shut-down device keys false" is "$(val "$(plist "$B")" ReduceTransparencyEnabled)$(val "$(plist "$B")" EnhancedBackgroundContrastEnabled)" 00
expect "on: markers full (the old .wsm-tuned no longer counts)" is "$(marker "$A") $(marker "$B")" "full full"
expect "aliases: reduced" is "$(last reduced)" '{"setting":"reduced","macos":"reduced","simulators":3,"simulators_reduced":2}'
expect "aliases: full" is "$(last full)" '{"setting":"full","macos":"full","simulators":3,"simulators_reduced":0}'
expect "off --json prints only the JSON" is "$(glass off --json)" '{"setting":"reduced","macos":"reduced","simulators":3,"simulators_reduced":2}'
glass on >/dev/null

# The setting file: whitespace is ignored, anything but "reduced" is full.
printf '  reduced \n' > "$SET"
expect "setting file with spaces" has "$(glass status --json)" '"setting":"reduced"'
printf 'glass\n' > "$SET"
expect "unknown content is full" has "$(glass status --json)" '"setting":"full"'

# macOS protects com.apple.universalaccess: still exit 0, reported, macos unknown.
rm -f "$MOCK_DEFAULTS/com.apple.universalaccess"
out=$(MOCK_DEFAULTS_DENY=com.apple.universalaccess glass off); rc=$?
expect "protected domain: exit 0" is "$rc" 0
expect "protected domain: reported" has "$out" "macOS refused to change"
expect "protected domain: macos unknown, simulators still done" is "$(printf '%s\n' "$out" | tail -n 1)" '{"setting":"reduced","macos":"unknown","simulators":3,"simulators_reduced":2}'

# simctl spawn fails for the booted device: reported, its marker stays.
out=$(MOCK_SIM_SPAWN_FAIL="$A" glass on)
expect "spawn failure: reported" has "$out" "simulator $A (booted): could not be changed"
expect "spawn failure: marker kept" is "$(marker "$A") $(marker "$B")" "reduced full"
expect "spawn failure: counted" is "$(printf '%s\n' "$out" | tail -n 1)" '{"setting":"full","macos":"full","simulators":3,"simulators_reduced":1}'

# No Xcode: xcrun is never run (it would offer to install the tools); every device is written on disk.
: > "$MOCK_LOG"
out=$(MOCK_NO_XCODE=1 glass on)
expect "no Xcode: no xcrun" is "$(grep -c '^xcrun' "$MOCK_LOG" || true)" 0
expect "no Xcode: booted device written on disk" is "$(val "$(plist "$A")" ReduceTransparencyEnabled)" 0
expect "no Xcode: markers" is "$(marker "$A") $(marker "$B")" "full full"

# Usage and errors.
expect "unknown verb: exit 2" rc_is 2 glass frob
expect "two verbs: exit 2" rc_is 2 glass on off
expect "unknown option: exit 2" rc_is 2 glass status --frob
expect "help: exit 0" rc_is 0 glass --help
mkdir -p "$T/ro"; : > "$T/ro/file"
rc=0; out=$(WSM_SUPPORT_DIR="$T/ro/file/WSM" glass off 2>/dev/null) || rc=$?
expect "setting cannot be saved: exit 1" is "$rc" 1
expect "setting cannot be saved: JSON still last" has "$out" '{"setting":"full"'

# wsm-sim-tune.sh (zsh): transparency per booted device whenever its marker differs from the setting, apart from
# the one-time tune (.wsm-tuned). Output: TUNED / GLASS / BOOTING lines (the host looks for BOOTING only).
if command -v zsh >/dev/null 2>&1; then
    tune() { PATH="$R/tests/guest/mock-glass:$PATH" zsh "$R/src/wsm-guest/agent/wsm-sim-tune.sh"; }
    E=55555555-5555-5555-5555-555555555555   # booted for the first time
    mkdir -p "$DEV/$E/data/Library/Preferences"
    printf 'reduced\n' > "$SET"
    printf 'full\n' > "$DEV/$A/data/Library/Preferences/.wsm-transparency"
    export MOCK_SIM_BOOTED="$A $E"
    : > "$MOCK_LOG"
    out=$(tune)
    expect "sim-tune: tuned device gets the setting (GLASS)" has "$out" "GLASS $A reduced"
    expect "sim-tune: tuned device not tuned again" is "$(printf '%s\n' "$out" | grep -c "TUNED $A" || true)" 0
    expect "sim-tune: new device tuned" has "$out" "TUNED $E"
    expect "sim-tune: new device gets the setting" has "$out" "GLASS $E reduced"
    expect "sim-tune: keys written" is "$(val "sim-$A-com.apple.Accessibility" ReduceTransparencyEnabled)$(val "sim-$A-com.apple.Accessibility" EnhancedBackgroundContrastEnabled)" 11
    expect "sim-tune: Reduce Motion still on for a new device" is "$(val "sim-$E-com.apple.Accessibility" ReduceMotionEnabled)" 1
    expect "sim-tune: markers" is "$(marker "$A") $(marker "$E")" "reduced reduced"
    expect "sim-tune: shut-down device left alone" is "$(marker "$B")" full
    expect "sim-tune: second run changes nothing" is "$(tune)" ""
    rm -f "$SET"
    expect "sim-tune: setting back to full (no file)" is "$(tune | sort | tr '\n' ' ')" "GLASS $A full GLASS $E full "
    expect "sim-tune: full writes false" is "$(val "sim-$E-com.apple.Accessibility" ReduceTransparencyEnabled)$(val "sim-$E-com.apple.Accessibility" EnhancedBackgroundContrastEnabled)" 00
    out=$(MOCK_SIM_SPAWN_FAIL="$E" MOCK_SIM_BOOTED="$E" tune; printf 'reduced\n' > "$SET"; MOCK_SIM_SPAWN_FAIL="$E" MOCK_SIM_BOOTED="$E" tune)
    expect "sim-tune: spawn failure prints no GLASS" is "$out" ""
    expect "sim-tune: spawn failure keeps the marker" is "$(marker "$E")" full
    expect "sim-tune: BOOTING still reported" has "$(MOCK_SIM_BOOTING=$D tune)" "BOOTING"
else
    echo "ok - sim-tune: zsh not installed, skipped"
fi
exit $fail
