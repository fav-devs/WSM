#!/bin/sh
# First-boot provisioning for a fresh macOS guest (docs/unattended-setup.md).
#
# Runs once, as root, from the LaunchDaemon com.wsm.firstboot (installed before the first boot by
# wsm-stage-firstboot.sh in Recovery), before anyone logs in. It reads a provisioning manifest
# built on Windows (scripts/build-provision-image.py / .ps1) and:
#   1. marks Setup Assistant done (same keys as wsm-offline-setup.sh, checked by a test),
#   2. creates the account from a salted PBKDF2-SHA512 hash (no plain password needed),
#   3. applies language, region, keyboard layout, time zone and computer name,
#   4. turns on Remote Login with WSM's public key,
#   5. installs the agent files that came with the payload,
#   6. only if the manifest opts in: automatic login (kcpassword) and password-less sudo,
#   7. records the adaptive-memory wish (on unless memory_adaptive=no) for wsmg, which sets it up once the guest tools
#      are installed (wsmg memory setup: it needs WsmBus.kext, the bus device and a built wsm-memd),
#   8. removes the payload (secrets), its LaunchDaemon and itself; keeps a log without secrets.
# Every step is idempotent and recorded, so a reboot in the middle resumes where it stopped.
# After 3 failed boots it gives up (and still removes the secrets and the daemon).
#
#   wsm-firstboot.sh [--payload <dir>] [--root <dir>] [--dry-run] [--no-cleanup]
#     --payload   directory with wsm-provision.conf (default /Library/WSM/firstboot/payload)
#     --root      operate on a directory tree instead of / (tests; commands still run, from
#                 $WSM_FIRSTBOOT_TEST_PATH when set)
#     --dry-run   print what would be done, change nothing
#     --no-cleanup  keep payload, daemon and script (debugging)
#
# The manifest is a list of key=value lines; it is parsed, never sourced, and every key has a
# whitelist pattern (see read_manifest). Example: wsm-provision.example.conf.
set -eu
umask 022
LABEL=com.wsm.firstboot
PAYLOAD=/Library/WSM/firstboot/payload
R="" DRY=0 CLEANUP=1
while [ $# -gt 0 ]; do
    case "$1" in
        --payload) PAYLOAD=$2; shift 2 ;;
        --root) R=$2; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        --no-cleanup) CLEANUP=0; shift ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "wsm-firstboot: unknown argument $1" >&2; exit 2 ;;
    esac
done
if [ -n "$R" ]; then
    R=$(cd "$R" && pwd)
    [ -n "${WSM_FIRSTBOOT_TEST_PATH:-}" ] && PATH="$WSM_FIRSTBOOT_TEST_PATH:$PATH"
elif [ "$(id -u)" != 0 ]; then
    echo "wsm-firstboot: run as root" >&2; exit 2
fi
p() { printf '%s%s' "$R" "$1"; }          # a path inside the target system
STATE=$(p /Library/WSM/firstboot)
LOG=$STATE/firstboot.log
if [ "$DRY" = 0 ]; then mkdir -p "$STATE/steps"; chmod 700 "$STATE"; fi

log() {
    line="$(date '+%Y-%m-%d %H:%M:%S') wsm-firstboot: $*"
    echo "$line"
    [ "$DRY" = 1 ] || echo "$line" >> "$LOG"
}
die() { log "ERROR: $*"; exit 1; }
run() { if [ "$DRY" = 1 ]; then echo "would run: $*"; else "$@"; fi; }
# Files written by this script: in dry-run mode only described.
write_file() {   # <path> <mode> ; content on stdin
    if [ "$DRY" = 1 ]; then echo "would write $1 (mode $2)"; cat >/dev/null; return; fi
    mkdir -p "$(dirname "$1")"
    cat > "$1.tmp.$$"
    chmod "$2" "$1.tmp.$$"
    mv "$1.tmp.$$" "$1"
}
done_step() { [ -f "$STATE/steps/$1" ]; }
mark_step() { [ "$DRY" = 1 ] || date '+%s' > "$STATE/steps/$1"; }

# ---------------------------------------------------------------------------------------------
# Manifest

M_version="" M_user_name="" M_user_full_name="" M_user_uid=501 M_user_admin=yes
M_user_shadow_hash="" M_user_password_file="" M_ssh_authorized_keys="" M_remote_login=""
M_language="" M_locale="" M_keyboard_layout_id="" M_keyboard_layout_name="" M_keyboard_input_source=""
M_timezone="" M_computer_name="" M_autologin=no M_autologin_kcpassword="" M_sudo_nopasswd=no
M_install_agent=yes M_skip_setup_assistant=yes M_memory_adaptive=yes M_memory_limit_mib=""

matches() { printf '%s' "$1" | LC_ALL=C grep -Eqx -- "$2"; }
yesno='(yes|no)'
fname='[A-Za-z0-9_-][A-Za-z0-9._-]{0,63}'

read_manifest() {   # <file>
    [ -f "$1" ] || die "no manifest at $1"
    n=0
    cr=$(printf '\r')
    while IFS= read -r line || [ -n "$line" ]; do
        n=$((n + 1))
        line=${line%"$cr"}                                       # written on Windows: CRLF
        case "$line" in ''|'#'*) continue ;; esac
        case "$line" in *=*) ;; *) log "manifest line $n ignored (no '=')"; continue ;; esac
        k=${line%%=*} v=${line#*=}
        if printf '%s' "$v" | LC_ALL=C grep -q '[[:cntrl:]]'; then die "manifest line $n: control character in $k"; fi
        pat=""
        case "$k" in
            version) pat='1' ;;
            user_name) pat='[a-z][a-z0-9_-]{0,30}' ;;
            user_full_name) pat='[^"\\]{1,128}' ;;
            user_uid) pat='5[0-9][0-9]' ;;
            user_admin|remote_login|autologin|sudo_nopasswd|install_agent|skip_setup_assistant|memory_adaptive) pat=$yesno ;;
            memory_limit_mib) pat='(0|[1-9][0-9]{3,6})' ;;
            user_shadow_hash|user_password_file|ssh_authorized_keys|autologin_kcpassword) pat=$fname ;;
            language) pat='[a-z]{2,3}(-[A-Za-z0-9]{2,8}){0,3}' ;;
            locale) pat='[a-z]{2,3}(_[A-Za-z0-9]{2,4}){0,2}' ;;
            keyboard_layout_id) pat='-?[0-9]{1,6}' ;;
            keyboard_layout_name) pat='[A-Za-z0-9 ._()/-]{1,64}' ;;
            keyboard_input_source) pat='com\.apple\.keylayout\.[A-Za-z0-9._-]{1,64}' ;;
            timezone) pat='[A-Za-z0-9_+-]{1,32}(/[A-Za-z0-9_+-]{1,32}){0,2}' ;;
            computer_name) pat='[A-Za-z0-9][A-Za-z0-9 -]{0,62}' ;;
            *) log "manifest line $n: unknown key '$k' ignored"; continue ;;
        esac
        matches "$v" "$pat" || die "manifest line $n: invalid value for $k"
        case "$k" in
            version) M_version=$v ;;
            user_name) M_user_name=$v ;;
            user_full_name) M_user_full_name=$v ;;
            user_uid) M_user_uid=$v ;;
            user_admin) M_user_admin=$v ;;
            remote_login) M_remote_login=$v ;;
            autologin) M_autologin=$v ;;
            sudo_nopasswd) M_sudo_nopasswd=$v ;;
            install_agent) M_install_agent=$v ;;
            skip_setup_assistant) M_skip_setup_assistant=$v ;;
            memory_adaptive) M_memory_adaptive=$v ;;
            memory_limit_mib) M_memory_limit_mib=$v ;;
            user_shadow_hash) M_user_shadow_hash=$v ;;
            user_password_file) M_user_password_file=$v ;;
            ssh_authorized_keys) M_ssh_authorized_keys=$v ;;
            autologin_kcpassword) M_autologin_kcpassword=$v ;;
            language) M_language=$v ;;
            locale) M_locale=$v ;;
            keyboard_layout_id) M_keyboard_layout_id=$v ;;
            keyboard_layout_name) M_keyboard_layout_name=$v ;;
            keyboard_input_source) M_keyboard_input_source=$v ;;
            timezone) M_timezone=$v ;;
            computer_name) M_computer_name=$v ;;
        esac
    done < "$1"
    [ "$M_version" = 1 ] || die "manifest: version=1 missing"
    [ -n "$M_user_name" ] || die "manifest: user_name missing"
    case "$M_user_name" in root|daemon|nobody|admin|wheel|staff|guest|everyone|sudo) die "manifest: reserved user_name" ;; esac
    [ "$M_user_uid" -ge 501 ] || die "manifest: user_uid must be 501..599"
    [ -n "$M_user_full_name" ] || M_user_full_name=$M_user_name
    [ -n "$M_user_shadow_hash$M_user_password_file" ] || die "manifest: user_shadow_hash (or user_password_file) missing"
    [ -n "$M_remote_login" ] || { if [ -n "$M_ssh_authorized_keys" ]; then M_remote_login=yes; else M_remote_login=no; fi; }
    if [ "$M_autologin" = yes ] && [ -z "$M_autologin_kcpassword" ]; then die "manifest: autologin=yes needs autologin_kcpassword"; fi
    if [ -n "$M_timezone" ] && [ ! -e "$(p "/usr/share/zoneinfo/$M_timezone")" ]; then die "manifest: unknown time zone $M_timezone"; fi
    if [ -n "$M_memory_limit_mib" ] && [ "$M_memory_limit_mib" != 0 ] && { [ "$M_memory_limit_mib" -lt 2048 ] || [ "$M_memory_limit_mib" -gt 4194304 ]; }; then
        die "manifest: memory_limit_mib must be 0 or 2048..4194304"
    fi
    if [ -n "$M_keyboard_layout_id$M_keyboard_input_source" ] && [ -z "$M_keyboard_layout_name" ]; then die "manifest: keyboard_layout_name missing"; fi
    for f in "$M_user_shadow_hash" "$M_user_password_file" "$M_ssh_authorized_keys" "$M_autologin_kcpassword"; do
        [ -z "$f" ] || [ -f "$PAYLOAD/$f" ] || die "manifest names $f, which is not in the payload"
    done
}

# ---------------------------------------------------------------------------------------------
# Setup Assistant. The key lists are the ones wsm-offline-setup.sh writes (tests/guest check that
# both scripts stay in sync); keep them identical when Apple adds a pane.

DIDSEE_KEYS="DidSeeAccessibility DidSeeActivationLock DidSeeAgeRange DidSeeAnalytics DidSeeAppStore DidSeeAppearance \
DidSeeAppearanceSetup DidSeeApplePaySetup DidSeeAutoUpdatePrompt DidSeeCloudSetup DidSeeCrashReporter \
DidSeeDiagnostics DidSeeDiskEncryption DidSeeFileVault DidSeeLockdownMode DidSeePrivacy DidSeeSafety \
DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup DidSeeSyncSetup2 DidSeeTermsOfAddress DidSeeTouchIDSetup \
DidSeeiCloudLoginForStorageServices DidSeeTrueTone DidSeeIntelligence DidSeeAvatarSetup DidSeeWallpaper"
SKIP_ITEMS="Accessibility Appearance AppleID AppStore Biometric Diagnostics DisplayTone FileVault iCloudDiagnostics \
iCloudStorage Intelligence Keyboard Location Lockdown OSShowcase Payment Privacy Region Restore \
ScreenSaver ScreenTime Siri SoftwareUpdate TermsOfAddress TOS TouchIDSetup UnlockWithWatch Wallpaper \
Welcome AdditionalPrivacySettings Safety TapToSetup EnableLockdownMode Registration"

VER=$(sw_vers -productVersion 2>/dev/null || true)
BLD=$(sw_vers -buildVersion 2>/dev/null || true)

setup_assistant_system() {
    run touch "$(p /private/var/db/.AppleSetupDone)" "$(p /private/var/db/.AppleDiagnosticsSetupDone)"
    run rm -f "$(p /private/var/db/.AppleSetupTermsOfService)" "$(p /private/var/db/.AppleSetupResume)"
    gsa=$(p /Library/Preferences/com.apple.SetupAssistant)
    run defaults write "$gsa" DidRunFLO -bool true
    run defaults write "$gsa" DidSeeCloudSetup -bool true
    run defaults write "$gsa" MiniBuddyLaunchReason -int 0
    run defaults write "$gsa" MiniBuddyLaunchedPostMigration -bool true
    run defaults write "$gsa" MiniBuddyShouldLaunchToResumeMigration -bool false
    run defaults write "$gsa" MiniBuddyShouldLaunchToResumeSetup -bool false
    run defaults write "$gsa" PostMacBuddyCleanupCompleted -bool true
    [ -z "$VER" ] || run defaults write "$gsa" LastPreLoginTasksPerformedVersion -string "$VER"
    [ -z "$BLD" ] || run defaults write "$gsa" LastPreLoginTasksPerformedBuild -string "$BLD"
    cp_dir=$(p /private/var/db/ConfigurationProfiles/Settings)
    run mkdir -p "$cp_dir"
    run touch "$cp_dir/.cloudConfigProfileInstalled" "$cp_dir/.cloudConfigRecordNotFound"
    run rm -f "$cp_dir/.cloudConfigHasActivationRecord" "$cp_dir/.cloudConfigRecordFound"
    managed_skip "$(p "/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist")"
}

managed_skip() {   # <plist>
    run mkdir -p "$(dirname "$1")"
    run rm -f "$1"
    # shellcheck disable=SC2086  # SKIP_ITEMS is a word list
    run defaults write "$1" SkipSetupItems -array $SKIP_ITEMS
    for k in SkipCloudSetup SkipiCloudStorageSetup SkipPrivacySetup SkipSiriSetup SkipTrueTone SkipScreenTime \
             SkipTouchIDSetup SkipFirstLoginOptimization; do
        run defaults write "$1" "$k" -bool true
    done
    run chmod 644 "$1"
}

setup_assistant_user() {   # <home>
    sa="$1/Library/Preferences/com.apple.SetupAssistant.plist"
    run mkdir -p "$1/Library/Preferences"
    for k in $DIDSEE_KEYS; do run defaults write "$sa" "$k" -bool true; done
    [ -z "$VER" ] || run defaults write "$sa" DidSeeNewFeaturesProductVersion -string "$VER"
    for k in LastSeenCloudProductVersion LastSeenSyncProductVersion LastSeenDiagnosticsProductVersion LastSeenSiriProductVersion; do
        run defaults write "$sa" "$k" -string "${VER:-99}"
    done
    run defaults write "$sa" LastSeenBuddyBuildVersion -string "${BLD:-99Z999}"
    run defaults write "$sa" GestureMovieSeen none
    run defaults write "$sa" MiniBuddyLaunchReason -int 0
    run defaults write "$sa" MiniBuddyLaunchedPostMigration -bool true
    run defaults write "$sa" MiniBuddyShouldLaunchToResumeSetup -bool false
    run defaults write "$sa" SkipFirstLoginOptimization -bool true
    managed_skip "$(p "/Library/Managed Preferences/$M_user_name/com.apple.SetupAssistant.managed.plist")"
    run touch "$1/.skipbuddy"
    if [ -n "$VER" ] && [ -n "$BLD" ]; then
        lw="$1/Library/Preferences/com.apple.loginwindow"
        run defaults write "$lw" BuildVersionStampAsString -string "$BLD"
        run defaults write "$lw" SystemVersionStampAsString -string "$VER"
        run defaults write "$lw" lastUpdatedBuildVersion -string "$BLD"
        run defaults write "$lw" lastUpdatedSystemVersion -string "$VER"
    fi
}

# ---------------------------------------------------------------------------------------------
# Account

DSLOCAL=$(p /private/var/db/dslocal/nodes/Default)
user_exists() { dscl . -read "/Users/$M_user_name" UniqueID >/dev/null 2>&1; }
user_uid() { dscl . -read "/Users/$M_user_name" UniqueID 2>/dev/null | awk '/UniqueID:/ {print $2}'; }
uid_taken() { [ -n "$(dscl . -search /Users UniqueID "$M_user_uid" 2>/dev/null)" ]; }

# Stores the hash. The value is the binary property list {"SALTED-SHA512-PBKDF2": {entropy,
# iterations, salt}} as macOS keeps it in ShadowHashData. Primary: the OpenDirectory API (through
# JXA, the hash passed in the environment, never on a command line). Fallback: the dslocal record
# file, then opendirectoryd is restarted to reload it.
set_shadow_hash() {   # <hash plist file (XML or binary)>
    tmp="$STATE/shadowhash.$$.plist"
    if [ "$DRY" = 1 ]; then echo "would store the password hash of $M_user_name"; return; fi
    cp "$1" "$tmp"
    plutil -convert binary1 "$tmp" || { rm -f "$tmp"; die "shadow hash is not a property list"; }
    plutil -extract SALTED-SHA512-PBKDF2.iterations raw -o - "$tmp" >/dev/null 2>&1 || { rm -f "$tmp"; die "shadow hash has no SALTED-SHA512-PBKDF2 entry"; }
    b64=$(base64 < "$tmp" | tr -d '\n')
    rm -f "$tmp"
    dscl . -create "/Users/$M_user_name" AuthenticationAuthority ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"
    # shellcheck disable=SC2016  # JXA source: $ is ObjC's bridge, not a shell variable
    if WSM_SHADOW_B64=$b64 WSM_USER=$M_user_name osascript -l JavaScript -e '
        ObjC.import("OpenDirectory");
        const env = $.NSProcessInfo.processInfo.environment;
        const data = $.NSData.alloc.initWithBase64EncodedStringOptions(env.objectForKey("WSM_SHADOW_B64"), 0);
        const node = $.ODNode.nodeWithSessionTypeError($.ODSession.defaultSession, $.kODNodeTypeLocalNodes, null);
        const rec = node.recordWithRecordTypeNameAttributesError($.kODRecordTypeUsers, env.objectForKey("WSM_USER"), null, null);
        if (!data || !rec || !rec.setValueForAttributeError(data, "dsAttrTypeNative:ShadowHashData", null)) throw "failed";
    ' >/dev/null 2>&1; then
        log "password hash stored (OpenDirectory)"
    else
        rec="$DSLOCAL/users/$M_user_name.plist"
        [ -f "$rec" ] || die "no dslocal record for $M_user_name"
        plutil -replace ShadowHashData -array "$rec"
        plutil -insert ShadowHashData.0 -data "$b64" "$rec"
        run killall opendirectoryd || true            # launchd restarts it; it re-reads the record
        log "password hash stored (dslocal record)"
    fi
    unset b64
}

create_user() {
    u=$M_user_name
    if user_exists; then
        have=$(user_uid)
        [ "$have" = "$M_user_uid" ] || die "an account $u exists with UniqueID $have (expected $M_user_uid): not touching it"
        log "account $u exists"
    else
        if uid_taken; then die "UniqueID $M_user_uid is used by another account"; fi
        run dscl . -create "/Users/$u"
        run dscl . -create "/Users/$u" UserShell /bin/zsh
        run dscl . -create "/Users/$u" RealName "$M_user_full_name"
        run dscl . -create "/Users/$u" UniqueID "$M_user_uid"
        run dscl . -create "/Users/$u" PrimaryGroupID 20
        run dscl . -create "/Users/$u" NFSHomeDirectory "/Users/$u"
        if [ -n "$M_user_shadow_hash" ]; then
            set_shadow_hash "$PAYLOAD/$M_user_shadow_hash"
        else
            log "warning: plain password file used (prefer user_shadow_hash)"
            if [ "$DRY" = 1 ]; then echo "would set the password of $u"
            else dscl . -passwd "/Users/$u" "$(cat "$PAYLOAD/$M_user_password_file")"; fi
        fi
        log "account $u created (UniqueID $M_user_uid)"
    fi
    if [ "$M_user_admin" = yes ]; then run dseditgroup -o edit -a "$u" -t user admin; fi
    run createhomedir -c -u "$u" >/dev/null 2>&1 || true
    run mkdir -p "$(p "/Users/$u")"
}

# ---------------------------------------------------------------------------------------------
# Language, region, keyboard, time zone, computer name

# Same entry wsm-fullsession-account.sh writes; the layout ID is optional (macOS finds the layout
# by name), the names come from the host's table (windows_region.cpp).
input_source_xml() {
    id=""
    [ -z "$M_keyboard_layout_id" ] || id="<key>KeyboardLayout ID</key><integer>$M_keyboard_layout_id</integer>"
    printf '<dict><key>InputSourceKind</key><string>Keyboard Layout</string>%s<key>KeyboardLayout Name</key><string>%s</string></dict>' \
        "$id" "$M_keyboard_layout_name"
}

apply_locale() {   # <home>
    for g in "$(p /Library/Preferences/.GlobalPreferences)" "$1/Library/Preferences/.GlobalPreferences"; do
        [ -z "$M_language" ] || run defaults write "$g" AppleLanguages -array "$M_language"
        [ -z "$M_locale" ] || run defaults write "$g" AppleLocale -string "$M_locale"
    done
    if [ -n "$M_keyboard_layout_name" ]; then
        x=$(input_source_xml)
        for h in "$(p /Library/Preferences/com.apple.HIToolbox)" "$1/Library/Preferences/com.apple.HIToolbox"; do
            run defaults write "$h" AppleEnabledInputSources -array "$x"
            run defaults write "$h" AppleSelectedInputSources -array "$x"
            [ -z "$M_keyboard_input_source" ] || run defaults write "$h" AppleCurrentKeyboardLayoutInputSourceID -string "$M_keyboard_input_source"
        done
    fi
    # QEMU's USB keyboard (0x627/1) would open Keyboard Setup Assistant: declare it ANSI.
    run defaults write "$(p /Library/Preferences/com.apple.keyboardtype)" keyboardtype -dict-add "1-1575-0" -int 40
    if [ -n "$M_timezone" ]; then
        if command -v systemsetup >/dev/null 2>&1; then run systemsetup -settimezone "$M_timezone" >/dev/null
        else run ln -sf "/var/db/timezone/zoneinfo/$M_timezone" "$(p /private/etc/localtime)"; fi
    fi
    if [ -n "$M_computer_name" ]; then
        host=$(printf '%s' "$M_computer_name" | tr ' ' '-')
        run scutil --set ComputerName "$M_computer_name"
        run scutil --set LocalHostName "$host"
        run scutil --set HostName "$host"
    fi
    log "language/region/keyboard/time zone applied"
}

# ---------------------------------------------------------------------------------------------
# Remote Login, agent, opt-ins

enable_ssh() {   # <home>
    if [ -n "$M_ssh_authorized_keys" ]; then
        run mkdir -p "$1/.ssh"
        run chmod 700 "$1/.ssh"
        write_file "$1/.ssh/authorized_keys" 600 < "$PAYLOAD/$M_ssh_authorized_keys"
    fi
    # Without membership, a com.apple.access_ssh group (if it exists) would lock the account out.
    run dseditgroup -o edit -a "$M_user_name" -t user com.apple.access_ssh >/dev/null 2>&1 || true
    run launchctl enable system/com.openssh.sshd
    run launchctl bootstrap system /System/Library/LaunchDaemons/ssh.plist 2>/dev/null || \
        run launchctl kickstart -k system/com.openssh.sshd || log "warning: sshd not started now (enabled for the next boot)"
    log "remote login on"
}

install_agent() {   # <home>
    a=$PAYLOAD/agent
    [ -d "$a" ] || { log "no agent files in the payload"; return 0; }
    if [ -d "$a/bin" ]; then
        run mkdir -p "$1/bin"
        for f in "$a/bin"/*; do
            [ -f "$f" ] || continue
            matches "$(basename "$f")" "$fname" || { log "skipped agent file $(basename "$f")"; continue; }
            run cp "$f" "$1/bin/"; run chmod 755 "$1/bin/$(basename "$f")"
        done
    fi
    if [ -d "$a/LaunchAgents" ]; then
        run mkdir -p "$1/Library/LaunchAgents"
        for f in "$a/LaunchAgents"/com.wsm.*.plist; do
            [ -f "$f" ] || continue
            lbl=$(plutil -extract Label raw -o - "$f" 2>/dev/null || true)
            [ "$lbl.plist" = "$(basename "$f")" ] || { log "skipped $(basename "$f"): Label does not match"; continue; }
            run cp "$f" "$1/Library/LaunchAgents/"; run chmod 644 "$1/Library/LaunchAgents/$(basename "$f")"
        done
    fi
    if [ -d "$a/src" ]; then
        run mkdir -p "$1/Library/Caches/WSM"
        run rm -rf "$1/Library/Caches/WSM/src"
        run cp -R "$a/src" "$1/Library/Caches/WSM/src"
    fi
    log "agent files installed"
}

enable_sudo() {
    f=$(p "/private/etc/sudoers.d/$M_user_name")
    echo "$M_user_name ALL=(ALL) NOPASSWD: ALL" | write_file "$f.new" 440
    if [ "$DRY" = 0 ]; then
        visudo -cf "$f.new" >/dev/null || { rm -f "$f.new"; die "sudoers line rejected by visudo"; }
        chown 0:0 "$f.new" 2>/dev/null || [ -n "$R" ] || die "chown $f"
        mv "$f.new" "$f"
    fi
    log "password-less sudo on (opted in)"
}

# Spotlight indexing off: it makes a VM with no real disk or GPU crawl for minutes after boot (load average over 100) and
# nothing in WSM needs it. Only on a live system (mdutil has no meaning for an offline target).
spotlight_off() {
    if [ -n "$R" ]; then log "spotlight: skipped (offline target)"; return 0; fi
    run mdutil -a -i off >/dev/null 2>&1 || log "spotlight: mdutil failed (left on)"
    log "spotlight indexing off"
}

# Adaptive memory: only the wish. Nothing is built yet (no Command Line Tools on a fresh system) and nothing runs as
# root from here; wsmg reads this after its install (wsmg memory setup, memory_auto) and marks it done.
record_memory() {
    f=$(p "/Library/Application Support/WSM/memory-setup.conf")
    {
        echo "# written by wsm-firstboot.sh: the adaptive-memory wish from the provisioning manifest (wsmg memory setup)"
        echo "adaptive = $M_memory_adaptive"
        [ -z "$M_memory_limit_mib" ] || [ "$M_memory_limit_mib" = 0 ] || echo "limit_mib = $M_memory_limit_mib"
    } | write_file "$f" 644
    if [ "$M_memory_adaptive" = yes ]; then log "adaptive memory: on (set up by wsmg once the guest tools are in)"
    else log "adaptive memory: off (memory_adaptive=no)"; fi
}

enable_autologin() {
    write_file "$(p /private/etc/kcpassword)" 600 < "$PAYLOAD/$M_autologin_kcpassword"
    run defaults write "$(p /Library/Preferences/com.apple.loginwindow)" autoLoginUser -string "$M_user_name"
    log "automatic login on (opted in)"
}

# ---------------------------------------------------------------------------------------------
# Cleanup: the payload holds the hash, kcpassword and possibly a password. Removed in every case.

cleanup() {   # <reason>
    [ "$CLEANUP" = 1 ] || { log "cleanup skipped (--no-cleanup)"; return 0; }
    run rm -rf "$(p /Library/WSM/firstboot/payload)"
    case "$PAYLOAD" in "$(p /Library/WSM/firstboot/payload)") ;; *) log "payload at $PAYLOAD left in place (not ours to delete)" ;; esac
    run rm -f "$(p "/Library/LaunchDaemons/$LABEL.plist")" "$(p /Library/WSM/firstboot/wsm-firstboot.sh)"
    log "cleaned up ($1)"
}

# ---------------------------------------------------------------------------------------------

main() {
    if [ -f "$STATE/done" ]; then log "already done"; cleanup "already done"; return 0; fi
    attempts=0
    [ -f "$STATE/attempts" ] && attempts=$(cat "$STATE/attempts" 2>/dev/null || echo 0)
    case "$attempts" in ''|*[!0-9]*) attempts=0 ;; esac
    attempts=$((attempts + 1))
    [ "$DRY" = 1 ] || echo "$attempts" > "$STATE/attempts"
    if [ "$attempts" -gt 3 ]; then
        log "giving up after 3 failed boots; see this log"
        [ "$DRY" = 1 ] || echo failed > "$STATE/done"
        cleanup "gave up"
        return 1
    fi
    log "start (attempt $attempts${VER:+, macOS $VER $BLD})"
    read_manifest "$PAYLOAD/wsm-provision.conf"
    H=$(p "/Users/$M_user_name")
    if [ "$M_skip_setup_assistant" = yes ] && ! done_step setup-system; then setup_assistant_system; mark_step setup-system; fi
    done_step user || { create_user; mark_step user; }
    if [ "$M_skip_setup_assistant" = yes ] && ! done_step setup-user; then setup_assistant_user "$H"; mark_step setup-user; fi
    done_step locale || { apply_locale "$H"; mark_step locale; }
    if [ "$M_remote_login" = yes ] && ! done_step ssh; then enable_ssh "$H"; mark_step ssh; fi
    if [ "$M_install_agent" = yes ] && ! done_step agent; then install_agent "$H"; mark_step agent; fi
    if [ "$M_sudo_nopasswd" = yes ] && ! done_step sudo; then enable_sudo; mark_step sudo; fi
    if [ "$M_autologin" = yes ] && ! done_step autologin; then enable_autologin; mark_step autologin; fi
    done_step memory || { record_memory; mark_step memory; }
    done_step spotlight || { spotlight_off; mark_step spotlight; }
    if [ "$DRY" = 0 ]; then
        chown -R "$M_user_uid:20" "$H" 2>/dev/null || [ -n "$R" ] || die "chown $H"
        # defaults run as root creates new files 0600; loginwindow and the user must read these.
        for f in .GlobalPreferences com.apple.HIToolbox com.apple.keyboardtype com.apple.loginwindow com.apple.SetupAssistant; do
            [ ! -f "$(p "/Library/Preferences/$f.plist")" ] || chmod 644 "$(p "/Library/Preferences/$f.plist")"
        done
        echo ok > "$STATE/done"
    fi
    log "provisioning complete"
    cleanup "done"
    if [ "$M_autologin" = yes ] && [ -z "$R" ] && [ "$DRY" = 0 ] && [ "$(stat -f %Su /dev/console 2>/dev/null)" = root ]; then
        log "restarting the login window for the automatic login"
        killall loginwindow 2>/dev/null || true
    fi
    if [ -z "$R" ] && [ "$DRY" = 0 ] && [ "$CLEANUP" = 1 ]; then
        launchctl bootout "system/$LABEL" 2>/dev/null || true     # ends this job; nothing after it
    fi
}

main
