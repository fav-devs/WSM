#!/bin/sh
# First-boot provisioning end to end on Linux: build the payload (scripts/build-provision-image.py),
# stage it into a fake Data volume (wsm-stage-firstboot.sh --data), run wsm-firstboot.sh --root
# against that tree with mocked macOS tools (mock-firstboot/, mock/plutil), and check the result.
#   sh test-firstboot.sh <repo root> <tmp dir>
set -eu
ROOT=$1
T=$2/firstboot-test
FB=$ROOT/src/wsm-guest/firstboot
BUILD="python3 -I $ROOT/scripts/build-provision-image.py"
export PATH="$ROOT/tests/guest/mock-firstboot:$ROOT/tests/guest/mock:$PATH"
export WSM_FIRSTBOOT_TEST_PATH="$ROOT/tests/guest/mock-firstboot:$ROOT/tests/guest/mock"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
# shellcheck disable=SC2329  # helpers called through expect/refuse
pl() { python3 -I -c 'import plistlib,sys; d=plistlib.load(open(sys.argv[1],"rb"))
for k in sys.argv[2].split("/"): d=d[int(k)] if isinstance(d,list) else d[k]
print(d.hex() if isinstance(d,bytes) else d)' "$1" "$2" 2>/dev/null; }
# shellcheck disable=SC2329
is() { [ "$(pl "$1" "$2")" = "$3" ]; }
# shellcheck disable=SC2329
logged() { grep -qF -- "$1" "$MOCK_LOG"; }
# shellcheck disable=SC2329
refuse_grep() { ! grep -q -- "$1" "$2"; }
# shellcheck disable=SC2329
mode() { [ "$(stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1")" = "$2" ]; }   # GNU or BSD stat

# A fresh fake system for each scenario: <dir> with private/var, Users, zoneinfo, mocks pointed at it.
new_system() {
    S=$1
    rm -rf "$S"; mkdir -p "$S/private/var/db" "$S/Users" "$S/Library/Preferences" "$S/usr/share/zoneinfo/Europe" "$S/private/etc"
    : > "$S/usr/share/zoneinfo/Europe/Zurich"
    export MOCK_ROOT="$S" MOCK_DSLOCAL="$S/private/var/db/dslocal/nodes/Default" MOCK_LOG="$S.log" MOCK_DEFAULTS_DIR="$S/defaults"
    : > "$MOCK_LOG"
}
# shellcheck disable=SC2120  # called with --dry-run through expect
fb() { sh "$FB/wsm-firstboot.sh" --root "$S" --payload "$S/Library/WSM/firstboot/payload" "$@"; }

rm -rf "$T"; mkdir -p "$T"
printf 'correct horse battery staple\n' > "$T/pw"
printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIGtestkeytestkeytestkeytestkeytestkeytestke wsm-runtime\r\n' > "$T/key.pub"
mkdir -p "$T/agent/bin" "$T/agent/LaunchAgents" "$T/agent/src/x"
printf '#!/bin/sh\necho hi\n' > "$T/agent/bin/wsm_winshot"
cp "$ROOT/src/wsm-guest-agent/notify/com.wsm.notify.plist" "$T/agent/LaunchAgents/"
printf '<plist version="1.0"><dict><key>Label</key><string>com.evil.other</string></dict></plist>' > "$T/agent/LaunchAgents/com.wsm.bad.plist"
echo src > "$T/agent/src/x/file.c"

# ---- 1. Builder -> stager -> first boot (defaults: no autologin, no sudo; OpenDirectory path fails -> dslocal)
$BUILD --stage-dir "$T/payload" --password-file "$T/pw" --authorized-keys "$T/key.pub" --iterations 10000 \
    --language de-CH --locale de_CH --keyboard 'com.apple.keylayout.SwissGerman:Swiss German' \
    --timezone Europe/Zurich --computer-name 'WSM Mac' --agent-dir "$T/agent" >/dev/null
expect "payload has no plain password" sh -c "! grep -rqF 'correct horse' '$T/payload'"
expect "payload has no kcpassword by default" [ ! -e "$T/payload/kcpassword" ]
new_system "$T/sys1"
expect "stage into the Data volume" sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
expect "daemon staged" [ -f "$S/Library/LaunchDaemons/com.wsm.firstboot.plist" ]
expect "setup marked done before first boot" [ -f "$S/private/var/db/.AppleSetupDone" ]
expect "payload staged privately" mode "$S/Library/WSM/firstboot/payload/shadowhash.plist" 600
expect "stager not in the payload" [ ! -e "$S/Library/WSM/firstboot/payload/wsm-stage-firstboot.sh" ]
expect "first boot runs" fb >"$T/out1" 2>&1
U=$S/private/var/db/dslocal/nodes/Default/users/wsm.plist
expect "account created with uid 501" is "$U" uid/0 501
expect "home and shell" is "$U" home/0 /Users/wsm
expect "ShadowHash authority" is "$U" authentication_authority/0 ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"
expect "hash stored in the record (fallback path)" python3 -I -c '
import plistlib,hashlib,sys
rec=plistlib.load(open(sys.argv[1],"rb")); d=plistlib.loads(rec["ShadowHashData"][0])["SALTED-SHA512-PBKDF2"]
sys.exit(hashlib.pbkdf2_hmac("sha512",b"correct horse battery staple",d["salt"],d["iterations"],128)!=d["entropy"])' "$U"
expect "opendirectoryd reloaded" logged "killall opendirectoryd"
expect "admin group" grep -qx wsm "$MOCK_DSLOCAL/groups/admin"
expect "ssh group" grep -qx wsm "$MOCK_DSLOCAL/groups/com.apple.access_ssh"
SA=$S/Users/wsm/Library/Preferences/com.apple.SetupAssistant.plist
expect "DidSee keys" is "$SA" DidSeeAppStore True
expect "LastSeen version from sw_vers" is "$SA" LastSeenBuddyBuildVersion 25B78
expect "managed skip items (system)" is "$S/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist" SkipSetupItems/0 Accessibility
expect "managed skip items (user)" is "$S/Library/Managed Preferences/wsm/com.apple.SetupAssistant.managed.plist" SkipCloudSetup True
expect "language" is "$S/Users/wsm/Library/Preferences/.GlobalPreferences.plist" AppleLanguages/0 de-CH
expect "system locale" is "$S/Library/Preferences/.GlobalPreferences.plist" AppleLocale de_CH
expect "keyboard layout" is "$S/Users/wsm/Library/Preferences/com.apple.HIToolbox.plist" "AppleSelectedInputSources/0/KeyboardLayout Name" "Swiss German"
expect "keyboard source id" is "$S/Library/Preferences/com.apple.HIToolbox.plist" AppleCurrentKeyboardLayoutInputSourceID com.apple.keylayout.SwissGerman
expect "QEMU keyboard declared" is "$S/Library/Preferences/com.apple.keyboardtype.plist" keyboardtype/1-1575-0 40
expect "time zone" logged "systemsetup -settimezone Europe/Zurich"
expect "computer name" logged "scutil --set ComputerName WSM Mac"
expect "host name" logged "scutil --set LocalHostName WSM-Mac"
expect "authorized_keys installed (LF)" sh -c "[ \"\$(tr -d '\n' < '$S/Users/wsm/.ssh/authorized_keys' | tail -c 11)\" = wsm-runtime ] && ! grep -q \"\$(printf '\r')\" '$S/Users/wsm/.ssh/authorized_keys'"
expect "authorized_keys mode" mode "$S/Users/wsm/.ssh/authorized_keys" 600
expect "sshd enabled" logged "launchctl enable system/com.openssh.sshd"
expect "agent binary" mode "$S/Users/wsm/bin/wsm_winshot" 755
expect "agent LaunchAgent" [ -f "$S/Users/wsm/Library/LaunchAgents/com.wsm.notify.plist" ]
expect "mislabelled LaunchAgent skipped" [ ! -e "$S/Users/wsm/Library/LaunchAgents/com.wsm.bad.plist" ]
expect "agent sources" [ -f "$S/Users/wsm/Library/Caches/WSM/src/x/file.c" ]
if [ "$(id -u)" = 0 ]; then
    expect "home owned by the user" [ "$(stat -c %u "$S/Users/wsm/Library/Preferences/com.apple.SetupAssistant.plist" 2>/dev/null || stat -f %u "$S/Users/wsm/Library/Preferences/com.apple.SetupAssistant.plist")" = 501 ]
else
    echo "ok - home ownership not checked (tests not run as root)"
fi
expect "loginwindow-readable prefs" mode "$S/Library/Preferences/.GlobalPreferences.plist" 644
expect "no autologin" [ ! -e "$S/private/etc/kcpassword" ]
expect "no sudoers file" [ ! -e "$S/private/etc/sudoers.d/wsm" ]
expect "manifest: adaptive memory on by default" grep -qx "memory_adaptive=yes" "$T/payload/wsm-provision.conf"
expect "adaptive memory wish recorded for wsmg" grep -qx "adaptive = yes" "$S/Library/Application Support/WSM/memory-setup.conf"
expect "no limit unless asked" refuse_grep limit_mib "$S/Library/Application Support/WSM/memory-setup.conf"
expect "the wish is readable by wsmg" mode "$S/Library/Application Support/WSM/memory-setup.conf" 644
expect "first boot logs the memory wish" grep -q "adaptive memory: on (set up by wsmg" "$S/Library/WSM/firstboot/firstboot.log"
expect "payload removed" [ ! -e "$S/Library/WSM/firstboot/payload" ]
expect "daemon removed" [ ! -e "$S/Library/LaunchDaemons/com.wsm.firstboot.plist" ]
expect "script removed" [ ! -e "$S/Library/WSM/firstboot/wsm-firstboot.sh" ]
expect "done marker" grep -qx ok "$S/Library/WSM/firstboot/done"
expect "log kept" [ -s "$S/Library/WSM/firstboot/firstboot.log" ]
H=$(python3 -I -c 'import plistlib,sys,base64; print(base64.b64encode(plistlib.load(open(sys.argv[1],"rb"))["ShadowHashData"][0]).decode()[:24])' "$U")
expect "log and mock log hold no hash or password" sh -c "! grep -rqF -e '$H' -e 'correct horse' '$S/Library/WSM' '$MOCK_LOG'"
expect "second run: nothing to do" fb >"$T/out1b" 2>&1
expect "second run says done" grep -q "already done" "$T/out1b"

# ---- 2. Opt-ins: autologin + sudo; OpenDirectory path succeeds; existing-user checks.
rm -rf "$T/payload2"
$BUILD --stage-dir "$T/payload2" --password-file "$T/pw" --iterations 10000 --autologin --sudo-nopasswd \
    --user alice --full-name 'Alice Example' --uid 502 --memory off --memory-limit-mib 6144 >/dev/null
new_system "$T/sys2"
sh "$T/payload2/wsm-stage-firstboot.sh" --data "$S" >/dev/null
expect "first boot with opt-ins" env MOCK_OSASCRIPT=ok sh "$FB/wsm-firstboot.sh" --root "$S" --payload "$S/Library/WSM/firstboot/payload" >"$T/out2" 2>&1
expect "hash through OpenDirectory (env, not argv)" logged "osascript-env user=alice shadow_b64_len="
expect "no dslocal edit on that path" sh -c "! grep -q 'killall opendirectoryd' '$MOCK_LOG'"
expect "osascript argv has no hash" sh -c "! grep 'osascript -l' '$MOCK_LOG' | grep -q 'SALTED\\|bplist'"
expect "kcpassword installed" cmp -s "$T/payload2/kcpassword" "$S/private/etc/kcpassword"
expect "kcpassword mode" mode "$S/private/etc/kcpassword" 600
expect "autoLoginUser" is "$S/Library/Preferences/com.apple.loginwindow.plist" autoLoginUser alice
expect "sudoers line" grep -qx 'alice ALL=(ALL) NOPASSWD: ALL' "$S/private/etc/sudoers.d/alice"
expect "sudoers mode" mode "$S/private/etc/sudoers.d/alice" 440
expect "no ssh without a key" sh -c "! grep -q 'com.openssh.sshd' '$MOCK_LOG'"
expect "uid 502" is "$S/private/var/db/dslocal/nodes/Default/users/alice.plist" uid/0 502
expect "full name" is "$S/private/var/db/dslocal/nodes/Default/users/alice.plist" realname/0 "Alice Example"
expect "adaptive memory opted out" grep -qx "adaptive = no" "$S/Library/Application Support/WSM/memory-setup.conf"
expect "adaptive memory limit kept" grep -qx "limit_mib = 6144" "$S/Library/Application Support/WSM/memory-setup.conf"

# Existing account with another uid is left alone.
new_system "$T/sys3"
sh "$T/payload2/wsm-stage-firstboot.sh" --data "$S" >/dev/null
dscl . -create /Users/alice UniqueID 777
refuse "foreign account with the same name refused" fb >"$T/out3" 2>&1
expect "reason logged" grep -q "exists with UniqueID 777" "$T/out3"
expect "payload kept for the next try" [ -d "$S/Library/WSM/firstboot/payload" ]
# uid taken by another name
new_system "$T/sys3b"
sh "$T/payload2/wsm-stage-firstboot.sh" --data "$S" >/dev/null
dscl . -create /Users/bob UniqueID 502
refuse "uid taken refused" fb >"$T/out3b" 2>&1

# ---- 3. Resume after a failed boot; give up after three.
new_system "$T/sys4"
sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
refuse "boot 1 fails in the middle (dscl)" env MOCK_DSCL_FAIL=RealName sh "$FB/wsm-firstboot.sh" --root "$S" --payload "$S/Library/WSM/firstboot/payload" >"$T/out4" 2>&1
expect "system step recorded" [ -f "$S/Library/WSM/firstboot/steps/setup-system" ]
expect "user step not recorded" [ ! -f "$S/Library/WSM/firstboot/steps/user" ]
expect "daemon still there for the next boot" [ -f "$S/Library/LaunchDaemons/com.wsm.firstboot.plist" ]
: > "$MOCK_LOG"
expect "boot 2 completes" fb >"$T/out4b" 2>&1
expect "finished steps not repeated" sh -c "! grep -q 'com.apple.SetupAssistant DidRunFLO' '$MOCK_LOG'"
expect "account finished on boot 2" is "$S/private/var/db/dslocal/nodes/Default/users/wsm.plist" uid/0 501
new_system "$T/sys5"
sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
for _ in 1 2 3; do MOCK_DSCL_FAIL=RealName fb >/dev/null 2>&1 || true; done
refuse "boot 4 gives up" fb >"$T/out5" 2>&1
expect "gave up message" grep -q "giving up" "$T/out5"
expect "secrets removed when giving up" [ ! -e "$S/Library/WSM/firstboot/payload" ]
expect "daemon removed when giving up" [ ! -e "$S/Library/LaunchDaemons/com.wsm.firstboot.plist" ]

# ---- 4. Manifest hardening: nothing runs for a bad manifest; dry run changes nothing.
bad() {   # <description> <line to append or replace>
    new_system "$T/sysbad"
    sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
    printf '%s\n' "$2" >> "$S/Library/WSM/firstboot/payload/wsm-provision.conf"
    refuse "$1" fb >"$T/outbad" 2>&1
    expect "$1: no account created" [ ! -e "$MOCK_DSLOCAL/users" ]
}
# shellcheck disable=SC2016  # the literal text is the attack being tested
bad "command substitution in a value" 'computer_name=$(reboot)'
bad "quote in full name" 'user_full_name=a"b'
bad "reserved user" 'user_name=root'
bad "path in a file name" 'user_shadow_hash=../../etc/passwd'
bad "uid out of range" 'user_uid=0'
bad "unknown time zone" 'timezone=Mars/Olympus'
bad "control character" "$(printf 'language=en\033[2J')"
bad "memory limit below 2 GB" 'memory_limit_mib=1024'
bad "memory_adaptive not yes/no" 'memory_adaptive=maybe'
new_system "$T/sysbad"
sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
printf 'colour=blue\r\nno equals sign\r\n' >> "$S/Library/WSM/firstboot/payload/wsm-provision.conf"
expect "unknown keys and CRLF tolerated" fb >"$T/outunk" 2>&1
expect "unknown key reported" grep -q "unknown key 'colour'" "$T/outunk"
new_system "$T/sysdry"
sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" >/dev/null
before=$(find "$S" | sort | cksum)
expect "dry run" fb --dry-run >"$T/outdry" 2>&1
expect "dry run wrote nothing" [ "$(find "$S" | sort | cksum)" = "$before" ]
expect "dry run describes the account" grep -q "would run: dscl . -create /Users/wsm UniqueID 501" "$T/outdry"
expect "stager dry run" sh "$T/payload/wsm-stage-firstboot.sh" --data "$S" --dry-run >/dev/null
refuse "stager refuses a directory without a manifest" sh "$FB/wsm-stage-firstboot.sh" --prov "$T" --data "$S"
exit $fail
