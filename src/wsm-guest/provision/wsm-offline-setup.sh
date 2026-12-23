#!/bin/sh
# Runs in macOS Recovery against the installed system's Data volume. Prepares a fresh macOS so it
# boots straight to an auto-logged-in session with remote login on, without Setup Assistant.
# Writes only to the Data volume; the sealed system volume is never touched.
#
#   sh wsm-offline-setup.sh <payload dir>
set -eu
P=${1:?payload dir}
log() { echo "wsm-setup: $*"; }

# The Data volume: the APFS volume with the Data role on the internal disk. WSM_DATA_VOLUME names
# it outright when there are two systems on the disk (macOS 27 is prepared from inside 26).
D=${WSM_DATA_VOLUME:-}
[ -n "$D" ] || for v in /Volumes/*; do
    case "$v" in */Installer|*/RECOVERY|*/WSMPAYLOAD) continue ;; esac
    if diskutil info "$v" 2>/dev/null | grep -q "APFS Volume Role: *Data"; then D=$v; fi
    if [ -z "$D" ] && [ -d "$v - Data/private/var" ]; then D="$v - Data"; fi
done
if [ -z "$D" ]; then
    for dev in $(diskutil apfs list | awk '/APFS Volume Disk \(Role\):/ && /Data/ {print $6}'); do
        diskutil mount "$dev" >/dev/null 2>&1 || true
        D=$(diskutil info "$dev" | awk -F': *' '/Mount Point/ {print $2}')
    done
fi
[ -n "$D" ] && [ -d "$D/private/var" ] || {
    log "no Data volume; mounted volumes and APFS layout follow"
    ls -1 /Volumes 2>/dev/null || true
    diskutil apfs list 2>/dev/null | grep -E 'APFS Container|APFS Volume Disk|Name:|Mount Point:' || true
    exit 2
}
log "data volume: $D"

DS="$D/private/var/db/dslocal/nodes/Default"
U=wsm
UID_=501
PW=$(cat "$P/password")

# 1. Account: dscl against the offline directory node.
if ! dscl -f "$DS" localonly -read "/Local/Target/Users/$U" >/dev/null 2>&1; then
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U"
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" UserShell /bin/zsh
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" RealName "WSM"
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" UniqueID $UID_
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" PrimaryGroupID 20
    dscl -f "$DS" localonly -create "/Local/Target/Users/$U" NFSHomeDirectory "/Users/$U"
    dscl -f "$DS" localonly -passwd "/Local/Target/Users/$U" "$PW"
    dscl -f "$DS" localonly -append "/Local/Target/Groups/admin" GroupMembership "$U"
    dscl -f "$DS" localonly -append "/Local/Target/Groups/com.apple.access_ssh" GroupMembership "$U" 2>/dev/null || true
fi
H="$D/Users/$U"
mkdir -p "$H/.ssh" "$H/Library/Preferences" "$H/Library/LaunchAgents"
cp "$P/authorized_keys" "$H/.ssh/authorized_keys"
chmod 700 "$H/.ssh"; chmod 600 "$H/.ssh/authorized_keys"
# WSM runs its maintenance (runtime profile, app installs) with sudo, without a prompt.
mkdir -p "$D/private/etc/sudoers.d"
echo "$U ALL=(ALL) NOPASSWD: ALL" > "$D/private/etc/sudoers.d/$U"
chown 0:0 "$D/private/etc/sudoers.d/$U"; chmod 440 "$D/private/etc/sudoers.d/$U"
log "account ready"

# 2. Skip Setup Assistant (system and per-user).
touch "$D/private/var/db/.AppleSetupDone"
touch "$D/private/var/db/.AppleDiagnosticsSetupDone" 2>/dev/null || true
SYS="${D% - Data}"
VER=$(defaults read "$SYS/System/Library/CoreServices/SystemVersion" ProductVersion 2>/dev/null || true)
BLD=$(defaults read "$SYS/System/Library/CoreServices/SystemVersion" ProductBuildVersion 2>/dev/null || true)
# Per-user screens after the first login ("Update Mac Automatically", App Store, sync, …): every
# DidSee key Tahoe's Setup Assistant knows (grep -ao 'DidSee[A-Za-z0-9]*' on Setup Assistant.app),
# plus the older ones, and no reason for the per-user mini setup to launch.
SA="$H/Library/Preferences/com.apple.SetupAssistant.plist"
for k in DidSeeAccessibility DidSeeActivationLock DidSeeAgeRange DidSeeAnalytics DidSeeAppStore DidSeeAppearance \
         DidSeeAppearanceSetup DidSeeApplePaySetup DidSeeAutoUpdatePrompt DidSeeCloudSetup DidSeeCrashReporter \
         DidSeeDiagnostics DidSeeDiskEncryption DidSeeFileVault DidSeeLockdownMode DidSeePrivacy DidSeeSafety \
         DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup DidSeeSyncSetup2 DidSeeTermsOfAddress DidSeeTouchIDSetup \
         DidSeeiCloudLoginForStorageServices DidSeeTrueTone DidSeeIntelligence DidSeeAvatarSetup DidSeeWallpaper; do
    defaults write "$SA" "$k" -bool true
done
[ -n "$VER" ] && defaults write "$SA" DidSeeNewFeaturesProductVersion -string "$VER"
# The installed version exactly: MiniBuddy (Setup Assistant -MiniBuddyYes) launches when these
# differ from the running system, and a fake "newer" 99Z999 differs too (it came up later and
# WSM hid every app window behind its setup guard).
defaults write "$SA" LastSeenCloudProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenSyncProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenDiagnosticsProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenSiriProductVersion -string "${VER:-99}"
defaults write "$SA" LastSeenBuddyBuildVersion -string "${BLD:-99Z999}"
defaults write "$SA" GestureMovieSeen none
defaults write "$SA" MiniBuddyLaunchReason -int 0
defaults write "$SA" MiniBuddyLaunchedPostMigration -bool true
defaults write "$SA" MiniBuddyShouldLaunchToResumeSetup -bool false
defaults write "$SA" SkipFirstLoginOptimization -bool true
# Opt out of macOS Analytics so MiniBuddy does not prompt to share diagnostics on Tahoe.
DIAG_DIR="$D/Library/Application Support/CrashReporter"
mkdir -p "$DIAG_DIR"
DIAG="$DIAG_DIR/DiagnosticMessagesHistory.plist"
defaults write "$DIAG" AutoSubmit -bool false
defaults write "$DIAG" AutoSubmitVersion -int 4
defaults write "$DIAG" ThirdPartyDataSubmit -bool false
defaults write "$DIAG" ThirdPartyDataSubmitVersion -int 4
defaults write "$DIAG" SeedOptOut -bool true
chmod 644 "$DIAG" 2>/dev/null || true
# Apple's license ("Terms and Conditions", then "welcome / Get Started"): Setup Assistant shows it
# while the installer's cookie exists ("Showing terms because cookie exists"); Agree deletes the
# cookie and records the first-run tasks as done. The user accepted the license with WSM's
# Install button, so do the same here.
rm -f "$D/private/var/db/.AppleSetupTermsOfService" "$D/private/var/db/.AppleSetupResume"
GSA="$D/Library/Preferences/com.apple.SetupAssistant"
defaults write "$GSA" DidRunFLO -bool true
defaults write "$GSA" DidSeeCloudSetup -bool true
defaults write "$GSA" MiniBuddyLaunchReason -int 0
defaults write "$GSA" MiniBuddyLaunchedPostMigration -bool true
defaults write "$GSA" MiniBuddyShouldLaunchToResumeMigration -bool false
defaults write "$GSA" MiniBuddyShouldLaunchToResumeSetup -bool false
defaults write "$GSA" PostMacBuddyCleanupCompleted -bool true
[ -n "$VER" ] && defaults write "$GSA" LastPreLoginTasksPerformedVersion -string "$VER"
[ -n "$BLD" ] && defaults write "$GSA" LastPreLoginTasksPerformedBuild -string "$BLD"
log "setup assistant skipped (license agreed${VER:+, macOS $VER $BLD})"
# MDM-style skip keys, as a device-management server would set them, so Setup Assistant has
# nothing left to show even if it starts once more (it came back on some Tahoe first boots):
#  - no device-enrollment record: no Remote Management screen and no network wait for one,
#  - SkipSetupItems for every pane, system-wide and for WSM's user.
CP="$D/private/var/db/ConfigurationProfiles/Settings"
mkdir -p "$CP"
touch "$CP/.cloudConfigProfileInstalled" "$CP/.cloudConfigRecordNotFound"
rm -f "$CP/.cloudConfigHasActivationRecord" "$CP/.cloudConfigRecordFound"
SKIP="Accessibility Appearance AppleID AppStore Biometric Diagnostics DisplayTone FileVault iCloudDiagnostics \
iCloudStorage Intelligence Keyboard Location Lockdown OSShowcase Payment Privacy Region Restore \
ScreenSaver ScreenTime Siri SoftwareUpdate TermsOfAddress TOS TouchIDSetup UnlockWithWatch Wallpaper \
Welcome AdditionalPrivacySettings Safety TapToSetup EnableLockdownMode Registration"
MP="$D/Library/Managed Preferences"
for plist in "$MP/com.apple.SetupAssistant.managed.plist" "$MP/$U/com.apple.SetupAssistant.managed.plist"; do
    mkdir -p "$(dirname "$plist")"
    rm -f "$plist"
    defaults write "$plist" SkipSetupItems -array $SKIP
    defaults write "$plist" SkipCloudSetup -bool true
    defaults write "$plist" SkipiCloudStorageSetup -bool true
    defaults write "$plist" SkipPrivacySetup -bool true
    defaults write "$plist" SkipSiriSetup -bool true
    defaults write "$plist" SkipTrueTone -bool true
    defaults write "$plist" SkipScreenTime -bool true
    defaults write "$plist" SkipTouchIDSetup -bool true
    defaults write "$plist" SkipFirstLoginOptimization -bool true
    chmod 644 "$plist"
done
touch "$H/.skipbuddy"
log "setup assistant skip keys written"

# 3. Automatic login (kcpassword holds the password, obfuscated as macOS expects).
cp "$P/kcpassword" "$D/private/etc/kcpassword" 2>/dev/null || cp "$P/kcpassword" "$D/private/var/db/kcpassword"
chmod 600 "$D/private/etc/kcpassword" 2>/dev/null || true
defaults write "$D/Library/Preferences/com.apple.loginwindow" autoLoginUser "$U"
defaults write "$D/Library/Preferences/com.apple.loginwindow" DisableScreenLock -bool true
log "auto login on"

# 4. Remote login (sshd) for the host's runtime service; reached only through 127.0.0.1 forwarding.
OVR="$D/private/var/db/com.apple.xpc.launchd/disabled.plist"
mkdir -p "$(dirname "$OVR")"
[ -f "$OVR" ] || defaults write "$OVR" _wsm -bool true
defaults write "$OVR" com.openssh.sshd -bool false
log "ssh enabled"

# 5. Runtime profile: per-user settings that cut background work and keep the display awake.
#    System daemons on the sealed volume stay as Apple ships them (the volume can't be modified);
#    they are disabled through the launchd override database, which lives on the Data volume.
for svc in com.apple.photoanalysisd com.apple.mediaanalysisd com.apple.photolibraryd com.apple.suggestd \
           com.apple.knowledge-agent com.apple.siriknowledged com.apple.assistantd com.apple.Siri.agent \
           com.apple.tipsd com.apple.gamed com.apple.newsd com.apple.weatherd com.apple.ScreenTimeAgent \
           com.apple.findmy.findmylocateagent com.apple.familycircled com.apple.followupd com.apple.parsecd \
           com.apple.intelligenceplatformd com.apple.generativeexperiencesd com.apple.spotlightknowledged; do
    defaults write "$D/private/var/db/com.apple.xpc.launchd/disabled.$UID_.plist" "$svc" -bool true
done
# Keep com.apple.mds enabled (as wsm-trim.sh does): disabling mds before first login deadlocks
# SettingsUAUPlugin/IndexSettings inside UserAccountUpdater and blocks Finder from starting.
for svc in com.apple.backupd-helper com.apple.backupd com.apple.metadata.mds.spindump \
           com.apple.softwareupdated com.apple.mobile.softwareupdated com.apple.analyticsd \
           com.apple.diagnosticd.osactivity; do
    defaults write "$OVR" "$svc" -bool true
done
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticCheckEnabled -bool false
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticDownload -bool false
# "Install macOS updates" on, while checks and downloads stay off: nothing is ever downloaded,
# so nothing installs. With it off, Tahoe's MiniBuddy ran its "Update Mac Automatically" upsell
# (MBTargetUserAutoUpdateEnrollmentUpsell) at every login, covering the session.
defaults write "$D/Library/Preferences/com.apple.SoftwareUpdate" AutomaticallyInstallMacOSUpdates -bool true
defaults write "$D/Library/Preferences/com.apple.TimeMachine" AutoBackup -bool false
defaults write "$D/Library/Preferences/com.apple.TimeMachine" DoNotOfferNewDisksForBackup -bool true
defaults write "$H/Library/Preferences/com.apple.screensaver" idleTime -int 0
defaults write "$D/Library/Preferences/com.apple.PowerManagement" "AC Power" -dict "Display Sleep Timer" -int 0 "System Sleep Timer" -int 0 "Disk Sleep Timer" -int 0
defaults write "$H/Library/Preferences/com.apple.dock" autohide -bool true
defaults write "$H/Library/Preferences/com.apple.dock" autohide-delay -float 86400
defaults write "$H/Library/Preferences/com.apple.dock" autohide-time-modifier -float 0
defaults write "$H/Library/Preferences/com.apple.dock" no-bouncing -bool true
defaults write "$H/Library/Preferences/com.apple.dock" launchanim -bool false
# Motion on (fluid in-app and web animations at ~60 fps). Transparency follows the user's visual effects setting
# (wsmg glass, ~/Library/Application Support/WSM/transparency): full, with Liquid Glass, unless that file says
# "reduced" (it does not exist yet at first boot, so this is the default, full).
RT=false TV=""
TF="$H/Library/Application Support/WSM/transparency"
if [ -f "$TF" ]; then read -r TV < "$TF" || true; fi
[ "$TV" = reduced ] && RT=true
defaults write "$H/Library/Preferences/com.apple.universalaccess" reduceMotion -bool false
defaults write "$H/Library/Preferences/com.apple.universalaccess" reduceTransparency -bool "$RT"
defaults write "$H/Library/Preferences/NSGlobalDomain" NSAutomaticWindowAnimationsEnabled -bool false
defaults write "$H/Library/Preferences/com.apple.loginwindow" TALLogoutSavesState -bool false
# Record the current macOS build/version for UserAccountUpdater so loginwindow launches Dock and
# Finder directly instead of stalling on first-login UserAccountUpdater/IndexSettings plugins.
if [ -n "$VER" ] && [ -n "$BLD" ]; then
    defaults write "$H/Library/Preferences/com.apple.loginwindow" BuildVersionStampAsString -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" SystemVersionStampAsString -string "$VER"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" lastUpdatedBuildVersion -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.loginwindow" lastUpdatedSystemVersion -string "$VER"
    defaults write "$H/Library/Preferences/com.apple.UserAccountUpdater" lastUpdatedBuildVersion -string "$BLD"
    defaults write "$H/Library/Preferences/com.apple.UserAccountUpdater" lastUpdatedSystemVersion -string "$VER"
fi
touch "$H/.hushlogin"
# Spotlight indexing off for the system volume (index lives on Data).
touch "$D/.metadata_never_index" 2>/dev/null || true
log "runtime profile applied"

# 6. Keyboard Setup Assistant: QEMU's USB keyboard (vendor 0x627, product 1) is unknown to
#    macOS, which opens a "cannot identify your keyboard" window on first login. Declare it ANSI.
defaults write "$D/Library/Preferences/com.apple.keyboardtype" keyboardtype -dict-add "1-1575-0" -int 40

# 7. First-login watchdog. On first login loginwindow waits for User Account Updater, whose
#    Settings plug-in (IndexSettings) can block for good on the trimmed runtime profile; the
#    desktop (Finder/Dock) never starts. The watchdog ends a stuck IndexSettings so login
#    continues, then removes itself once the runtime user's Finder is running.
mkdir -p "$D/Library/WSM" "$D/Library/LaunchDaemons"
cat > "$D/Library/WSM/first-login-watchdog.sh" <<'EOF'
#!/bin/sh
i=0
while [ $i -lt 240 ]; do
    if pgrep -x Finder >/dev/null 2>&1 && [ "$(stat -f %Su /dev/console)" = wsm ]; then break; fi
    for pid in $(pgrep -f SettingsUAUPlugin.bundle/Contents/Resources/IndexSettings); do
        et=$(ps -o etime= -p "$pid" | tr -d ' ')   # [[dd-]hh:]mm:ss, minutes zero-padded
        s=$(echo "$et" | awk -F'[-:]' 'NF>=2{s=$NF+$(NF-1)*60; if(NF>=3)s+=$(NF-2)*3600; if(NF>=4)s+=$(NF-3)*86400; print s}')
        [ "${s:-0}" -ge 120 ] && kill "$pid"   # running > 2 minutes
    done
    i=$((i + 1)); sleep 5
done
# Remove the plist first: bootout ends this script, so nothing after it runs.
rm -f /Library/LaunchDaemons/com.wsm.firstlogin.plist
launchctl bootout system/com.wsm.firstlogin 2>/dev/null
EOF
chmod 755 "$D/Library/WSM/first-login-watchdog.sh"
cat > "$D/Library/LaunchDaemons/com.wsm.firstlogin.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>com.wsm.firstlogin</string>
  <key>ProgramArguments</key><array><string>/Library/WSM/first-login-watchdog.sh</string></array>
  <key>RunAtLoad</key><true/>
</dict></plist>
EOF
chown 0:0 "$D/Library/LaunchDaemons/com.wsm.firstlogin.plist"
chmod 644 "$D/Library/LaunchDaemons/com.wsm.firstlogin.plist"
log "first-login fixes installed"

chown -R $UID_:20 "$H"
# `defaults write` from Recovery creates these root-only (0600). macOS ships them 0644, and
# loginwindow's auto-login doesn't happen when it can't read com.apple.loginwindow.plist.
chmod 644 "$D/Library/Preferences/"*.plist 2>/dev/null || true
echo WSM-SETUP-OK > "$D/private/var/db/.wsm-setup-done"
# The host shuts Recovery down next: everything above must be on the disk first.
sync; sync
log "done"
