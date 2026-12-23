#!/bin/zsh
# Runtime profile: gives the machine to the user's apps, not to macOS.
# Runs inside the runtime (as the runtime user, passwordless sudo). Idempotent and versioned:
# services are disabled persistently (launchd override database on the Data volume) and stopped
# now. Nothing on the sealed system volume is touched.
#
# Kept on purpose, because apps rely on them: accountsd, cloudd (CloudKit), contactsd, quicklook,
# talagent (window restoration), usernoted, coreaudiod, networking, mobileassetd (fonts),
# keychain/security, WindowServer/Dock/Finder (the session), wallpaper (WSM's flat backdrop).
VERSION=13
STAMP=/Library/WSM/trim-version
SIP_STAMP=/Library/WSM/trim-sip   # the SIP state the last full trim ran under (on | off)
U=$(id -u)
QUIET_JOBS=() QUIET_PROCS=()   # what this connect turns off or freezes on purpose: told to the watchdog (below)
# Keep the Dock out of captured application pixels, including runtimes already trimmed.
# (Not while Mac Desktop mode is on: wsm-desktop.sh keeps its marker file then, see there.)
DESKTOP_MARKER="$HOME/Library/Application Support/WSM/desktop-mode"
if [[ ! -e "$DESKTOP_MARKER" ]] && [[ "$(defaults read com.apple.dock autohide 2>/dev/null)" != 1 ||
      "$(defaults read com.apple.dock autohide-delay 2>/dev/null)" != 86400 ]]; then
    defaults write com.apple.dock autohide -bool true
    defaults write com.apple.dock autohide-delay -float 86400
    defaults write com.apple.dock autohide-time-modifier -float 0
    defaults write com.apple.dock no-bouncing -bool true
    killall Dock 2>/dev/null
fi
# MiniBuddy (Setup Assistant -MiniBuddyYes: "what's new", Apple Account, analytics after an
# update or new system components) would cover the session. Mark the running version as seen on
# every connect, so updates never bring it back. Never kill it: ending Setup Assistant while it
# runs in the session logs the user out (seen 2026-12-05: back at the login window).
SA_V=$(sw_vers -productVersion 2>/dev/null); SA_B=$(sw_vers -buildVersion 2>/dev/null)
if [[ -n "$SA_V" && -n "$SA_B" && "$(defaults read com.apple.SetupAssistant LastSeenBuddyBuildVersion 2>/dev/null)" != "$SA_B" ]]; then
    for k in LastSeenCloudProductVersion LastSeenSyncProductVersion LastSeenDiagnosticsProductVersion \
             LastSeenSiriProductVersion LastSeenAgeRangeSelectionProductVersion DidSeeNewFeaturesProductVersion; do
        defaults write com.apple.SetupAssistant $k -string "$SA_V"
    done
    defaults write com.apple.SetupAssistant LastSeenBuddyBuildVersion -string "$SA_B"
    defaults write com.apple.SetupAssistant MiniBuddyLaunchReason -int 0
    defaults write com.apple.SetupAssistant MiniBuddyShouldLaunchToResumeSetup -bool false
    sudo -n defaults write /Library/Preferences/com.apple.SetupAssistant LastPreLoginTasksPerformedVersion -string "$SA_V" 2>/dev/null
    sudo -n defaults write /Library/Preferences/com.apple.SetupAssistant LastPreLoginTasksPerformedBuild -string "$SA_B" 2>/dev/null
fi
# loginwindow starts MiniBuddy at every login while com.apple.loginwindow MiniBuddyLaunch is set,
# and only a completed MiniBuddy clears it (seen: MiniBuddyLaunchCount 16). Clear it every connect.
defaults read com.apple.loginwindow MiniBuddyLaunch >/dev/null 2>&1 && defaults delete com.apple.loginwindow MiniBuddyLaunch
# "Install macOS updates" on, while checks and downloads stay off: nothing is ever downloaded,
# so nothing installs. With it off, Tahoe's MiniBuddy ran its "Update Mac Automatically" upsell
# (MBTargetUserAutoUpdateEnrollmentUpsell) at every login, covering the session.
if [[ "$(defaults read /Library/Preferences/com.apple.SoftwareUpdate AutomaticallyInstallMacOSUpdates 2>/dev/null)" != 1 ||
      "$(defaults read /Library/Preferences/com.apple.SoftwareUpdate AutomaticDownload 2>/dev/null)" != 0 ||
      "$(defaults read /Library/Preferences/com.apple.SoftwareUpdate AutomaticCheckEnabled 2>/dev/null)" != 0 ]]; then
    sudo -n defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticCheckEnabled -bool false
    sudo -n defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticDownload -bool false
    sudo -n defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticallyInstallMacOSUpdates -bool true
fi
# Mac notifications -> Windows (docs/guest-notifications.md): with the switch file starting with
# "on", Notification Center (com.apple.notificationcenterui.agent) is kept; otherwise it is trimmed
# as before. Handled here, before the up-to-date check, so flipping the switch takes effect at the
# next connect without re-running the whole trim. usernoted (which records notifications) is never
# trimmed. The switch file is written only by WSM (install-notify.sh --on/--off) or the user.
NOTIFY_SWITCH="$HOME/Library/Application Support/WSM/notifications"
NC_JOB=com.apple.notificationcenterui.agent
notify_on() { [[ -f "$NOTIFY_SWITCH" ]] && [[ "$(sed -n '/^[[:space:]]*[^#[:space:]]/{s/[[:space:]]//g;p;q;}' "$NOTIFY_SWITCH" 2>/dev/null)" == (on|notifications=on) ]]; }
nc_disabled() { launchctl print-disabled gui/$U 2>/dev/null | grep -q "\"$NC_JOB\" => disabled"; }
if notify_on; then
    if nc_disabled || ! launchctl print gui/$U/$NC_JOB >/dev/null 2>&1; then
        launchctl enable gui/$U/$NC_JOB 2>/dev/null; sudo -n launchctl enable user/$U/$NC_JOB 2>/dev/null
        nc_plist=$(grep -l "<string>$NC_JOB</string>" /System/Library/LaunchAgents/*.plist 2>/dev/null | head -n 1)
        [[ -n "$nc_plist" ]] && launchctl bootstrap gui/$U "$nc_plist" 2>/dev/null
        echo "trim: notifications on, Notification Center kept"
    fi
elif ! nc_disabled; then                    # off (the default): trimmed, as before
    launchctl disable gui/$U/$NC_JOB 2>/dev/null; sudo -n launchctl disable user/$U/$NC_JOB 2>/dev/null
    sudo -n launchctl bootout gui/$U/$NC_JOB 2>/dev/null
fi
notify_on || QUIET_JOBS+=($NC_JOB)
# Bluetooth (docs/virtual-devices.md): with no controller in the VM, bluetoothd exits at once and launchd
# restarts it every ~30 s, and it kernel-panicked the guest twice (pmap_page_protect in bluetoothd's
# vm_fault), so it is trimmed. With a USB Bluetooth controller (WSM's virtual dongle wsm-bt, or one given
# to the Mac) it is kept. Handled here, before the up-to-date check, so turning Bluetooth on or off in
# WSM takes effect at the next connect.
BT_JOB=com.apple.bluetoothd
bt_present() { ioreg -p IOUSB -l -w0 2>/dev/null |
               grep -q -E '"bDeviceClass" = 224|"USB Product Name" = "(BCM20702A0|Bluetooth USB Host Controller|WSM Bluetooth)"'; }
bt_disabled() { launchctl print-disabled system 2>/dev/null | grep -q "\"$BT_JOB\" => disabled"; }
if bt_present; then
    if bt_disabled; then
        sudo -n launchctl enable system/$BT_JOB 2>/dev/null
        bt_plist=$(grep -l "<string>$BT_JOB</string>" /System/Library/LaunchDaemons/*.plist 2>/dev/null | head -n 1)
        [[ -n "$bt_plist" ]] && sudo -n launchctl bootstrap system "$bt_plist" 2>/dev/null
        echo "trim: a Bluetooth controller is attached, bluetoothd kept"
    fi
elif ! bt_disabled; then                    # no controller: trimmed
    sudo -n launchctl disable system/$BT_JOB 2>/dev/null
    sudo -n launchctl bootout system/$BT_JOB 2>/dev/null
fi
bt_present || QUIET_JOBS+=($BT_JOB)
# SIP (docs/sip.md; the Manager's "System Integrity Protection" toggle, `wsmg sip`). With SIP on, launchd ignores
# `launchctl disable` for Apple's own jobs and refuses bootout (error 150): it starts the Spotlight helpers at every
# boot and killall only makes it respawn them, so they are frozen instead (SIGSTOP stays until they exit; nothing
# WSM runs uses Spotlight search). With SIP off (what this boot runs with, as csrutil reports it: the "running"
# state of `wsmg sip status`) the disable is honoured and bootout works, so they are really stopped. Done at every
# connect, before the up-to-date check: launchd starts them again after each boot.
sip_off() { csrutil status 2>/dev/null | grep -q -E 'status: disabled|Filesystem Protections: disabled'; }
SPOTLIGHT_JOBS=(com.apple.corespotlightd com.apple.spotlightknowledged com.apple.spotlightknowledged.importer
                com.apple.spotlightknowledged.updater)
if sip_off; then
    SIP=off
    for j in $SPOTLIGHT_JOBS; do
        launchctl disable gui/$U/$j 2>/dev/null; sudo -n launchctl disable user/$U/$j 2>/dev/null
        launchctl bootout gui/$U/$j 2>/dev/null || sudo -n launchctl bootout gui/$U/$j 2>/dev/null
    done
    # a process frozen by an earlier SIP-on trim of this boot is let go: launchd has it under control now
    for p in corespotlightd spotlightknowledged; do sudo -n pkill -CONT -f "(^|/)$p" 2>/dev/null; done
else
    SIP=on
    for p in corespotlightd spotlightknowledged; do sudo -n pkill -STOP -f "(^|/)$p" 2>/dev/null; done
    QUIET_PROCS+=(corespotlightd spotlightknowledged)
fi
QUIET_JOBS+=($SPOTLIGHT_JOBS)
# Visual effects (Liquid Glass and transparency): macOS follows the user's setting (wsmg glass; the file
# ~/Library/Application Support/WSM/transparency says "reduced", otherwise full, the default). Here, before the
# up-to-date check, so a runtime trimmed when WSM still forced Reduce Transparency on gets the setting at its next
# connect. Best effort: macOS may protect com.apple.universalaccess (then System Settings > Accessibility > Display).
RT=false RT_NUM=0
[[ "$(sed -n '1{s/[[:space:]]//g;p;}' "$HOME/Library/Application Support/WSM/transparency" 2>/dev/null)" == reduced ]] &&
    { RT=true; RT_NUM=1; }
[[ "$(defaults read com.apple.universalaccess reduceTransparency 2>/dev/null)" == "$RT_NUM" ]] ||
    defaults write com.apple.universalaccess reduceTransparency -bool $RT 2>/dev/null
# Scroll like Windows (#173): macOS' "natural" scrolling turns the wheel and touchpad the other
# way round. Set once, so a user who turns it back on in macOS keeps it; activateSettings makes
# it apply now instead of at the next login.
if [[ ! -f ~/Library/WSM/scroll-direction-set ]]; then
    defaults write -g com.apple.swipescrolldirection -bool false
    /System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings -u 2>/dev/null
    mkdir -p ~/Library/WSM && touch ~/Library/WSM/scroll-direction-set
fi
# macOS 27: up to 0.2.8 WSM's profile for it (wsm27-tune.sh) switched off services that verify an
# Apple Account's iCloud data and sign in to the App Store (#261). On again, once; they start with
# the next sign-in.
if [[ "$(sw_vers -productVersion)" == 27.* && ! -f ~/Library/WSM/icloud-services-on ]]; then
    for j in com.apple.SecureBackupDaemon com.apple.amsaccountsd com.apple.syncdefaultsd com.apple.transparencyd com.apple.commerce; do
        launchctl enable gui/$U/$j 2>/dev/null
    done
    mkdir -p ~/Library/WSM && touch ~/Library/WSM/icloud-services-on
fi

# The jobs a full trim turns off (below the up-to-date check). Listed up here because the watchdog's list needs them
# at every connect.
user_jobs=(
  # Siri, Apple Intelligence, suggestions, knowledge graph
  com.apple.assistantd com.apple.assistant_service com.apple.assistant_cdmd com.apple.siri.context.service
  com.apple.siriactionsd com.apple.siriinferenced com.apple.siriknowledged com.apple.sirittsd com.apple.SiriTTSTrainingAgent
  com.apple.intelligencecontextd com.apple.intelligenceflowd com.apple.intelligenceplatformd com.apple.intelligencetasksd
  com.apple.generativeexperiencesd com.apple.knowledge-agent com.apple.knowledgeconstructiond com.apple.suggestd
  com.apple.duetexpertd com.apple.parsecd com.apple.parsec-fbf com.apple.triald com.apple.mlhostd com.apple.translationd
  com.apple.spotlightknowledged com.apple.spotlightknowledged.importer com.apple.spotlightknowledged.updater
  com.apple.ContextStoreAgent com.apple.routined com.apple.CoreRoutine.helperservice com.apple.biomesyncd
  # Spotlight UI and indexing helpers
  com.apple.Spotlight com.apple.corespotlightd com.apple.managedcorespotlightd com.apple.metadata.mdbulkimport com.apple.helpd
  # Messages, FaceTime, calls, continuity, sharing
  # (Messages itself stays on: see messages_user below)
  com.apple.callhistoryd com.apple.CallHistoryPluginHelper com.apple.CallHistorySyncHelper
  com.apple.callintelligenced com.apple.sharingd com.apple.rapportd com.apple.RapportUIAgent
  com.apple.sociallayerd com.apple.liveactivitiesd
  # Find My, family, Screen Time, device management
  com.apple.findmy.findmylocateagent com.apple.findmymacmessenger com.apple.icloud.findmydeviced.findmydevice-user-agent
  com.apple.icloud.searchpartyuseragent com.apple.familycircled com.apple.familynotificationd com.apple.FamilyControlsAgent
  com.apple.familycontrols.useragent com.apple.ScreenTimeAgent com.apple.ScreenTimeSettingsAgent com.apple.UsageTrackingAgent
  com.apple.dmd com.apple.AppSSOAgent
  # Photos, media, iCloud Drive, Music/TV libraries
  com.apple.photoanalysisd com.apple.photolibraryd com.apple.mediaanalysisd com.apple.cloudphotod com.apple.CloudPhotosConfiguration
  com.apple.amp.mediasharingd com.apple.AMPLibraryAgent com.apple.itunescloudd com.apple.bird
  # Ads, updates (the App Store and Apple ID stay on: see store_user below)
  com.apple.ap.adprivacyd com.apple.ap.promotedcontentd com.apple.SoftwareUpdateNotificationManager com.apple.financed
  # Widgets, news, weather, tips, games, home, wallet, maps, location history
  com.apple.chronod com.apple.newsd com.apple.weatherd com.apple.tipsd com.apple.gamed com.apple.homed com.apple.passd
  com.apple.navd com.apple.geod com.apple.CoreLocationAgent
  # (com.apple.notificationcenterui.agent: handled above, it depends on the notifications switch)
  # Contacts sync (contactsd itself stays), diagnostics, crash reporting, hardware we don't have
  com.apple.AddressBook.SourceSync com.apple.AddressBook.abd com.apple.AddressBook.AssistantService
  com.apple.metrickitd com.apple.diagnosticextensionsd com.apple.spindump_agent
  com.apple.accessibility.heard com.apple.wifi.WiFiAgent com.apple.remindd com.apple.SafariBookmarksSyncAgent
  com.apple.weatherd com.apple.tipsd com.apple.helpd
)
system_jobs=(
  com.apple.analyticsd com.apple.audioanalyticsd com.apple.ecosystemanalyticsd com.apple.wifianalyticsd
  com.apple.systemstats.analysis com.apple.systemstats.daily
  com.apple.systemstats.microstackshot_periodic com.apple.spindump com.apple.metadata.mds.spindump
  com.apple.PerfPowerServices com.apple.PerfPowerServicesExtended com.apple.perfpowermetricd
  com.apple.triald.system com.apple.modelmanagerd com.apple.contextstored
  com.apple.softwareupdated com.apple.mobile.softwareupdated com.apple.managedappdistributiond
  com.apple.gamepolicyd com.apple.findmymacd com.apple.findmymacmessenger com.apple.findmy.findmybeaconingd
  com.apple.icloud.findmydeviced com.apple.icloud.searchpartyd com.apple.backupd com.apple.backupd-helper
  com.apple.InstallerDiagnostics.installerdiagd com.apple.InstallerDiagnostics.installerdiagwatcher
  com.apple.wifip2pd com.apple.wifivelocityd com.apple.biometrickitd com.apple.inputanalyticsd com.apple.mediaanalysisd
)
# The guest watchdog (wsm-agent watchdog, docs/guest-watchdog.md) reports launchd jobs that restart in a loop. The
# jobs WSM turns off (with SIP on, launchd may start some of them anyway, and bluetoothd without a controller exits
# and is restarted every ~30 s) and the processes it freezes are WSM's doing, not news: listed here at every connect,
# the watchdog stays quiet about them.
QUIET_FILE="$HOME/Library/Application Support/WSM/watchdog/wsm-quiet"
mkdir -p "${QUIET_FILE:h}" 2>/dev/null &&
{ print -r -- "# Written by wsm-trim.sh (v$VERSION, SIP $SIP) at every connect: launchd jobs WSM turns off and processes it"
  print -r -- "# freezes on purpose. The watchdog does not report crash loops or runaways of these. Rewritten each time."
  quiet_all=($QUIET_JOBS $user_jobs $system_jobs)
  for j in ${(u)quiet_all}; do print -r -- "job $j"; done
  for p in ${(u)QUIET_PROCS}; do print -r -- "proc $p"; done
} > "$QUIET_FILE.new" && mv -f "$QUIET_FILE.new" "$QUIET_FILE"
# The stamp alone isn't proof: launchd writes its override database lazily, so a runtime that
# was powered off right after trimming kept the stamp but lost the disables (seen: 10 of ~140).
# Re-apply whenever a sentinel job is no longer disabled.
applied() { launchctl print-disabled gui/$U 2>/dev/null | grep -q '"com.apple.tipsd" => disabled' &&
            launchctl print-disabled gui/$U 2>/dev/null | grep -q '"com.apple.suggestd" => disabled'; }
# A change of SIP state reruns the whole trim: with SIP off, the system jobs it refused before can be disabled now.
[[ "$1" != "--force" && -f $STAMP && "$(cat $STAMP)" == "$VERSION" && "$(cat $SIP_STAMP 2>/dev/null)" == "$SIP" ]] && applied &&
    { echo "trim: up to date (v$VERSION, SIP $SIP)"; exit 0; }

# The App Store and Apple ID: kept on (WSM offers the App Store), and switched back on for
# runtimes trimmed before v8, which had them off.
store_user=(com.apple.appstoreagent com.apple.appstorecomponentsd com.apple.commerce com.apple.amsaccountsd
            com.apple.amsengagementd com.apple.identityservicesd com.apple.followupd com.apple.FollowUpUI)
# Messages (iMessage and text forwarding): kept on, and switched back on for runtimes trimmed before v12, which had them off.
messages_user=(com.apple.imagent com.apple.imcore.imtransferagent com.apple.imdpersistence.IMDPersistenceAgent
               com.apple.telephonyutilities.callservicesd com.apple.StatusKitAgent)
for j in $messages_user; do launchctl enable gui/$U/$j 2>/dev/null; sudo launchctl enable user/$U/$j 2>/dev/null; done
# The crash reporter stays on (v13): the watchdog reads its reports; it only runs when something crashes.
launchctl enable gui/$U/com.apple.ReportCrash 2>/dev/null; sudo launchctl enable user/$U/com.apple.ReportCrash 2>/dev/null
launchctl bootstrap gui/$U /System/Library/LaunchAgents/com.apple.ReportCrash.plist 2>/dev/null
# Its system half, and the helper that writes the .ips files: without them no report is ever written.
for j in com.apple.ReportCrash.Root com.apple.osanalytics.osanalyticshelper; do
  sudo launchctl enable system/$j 2>/dev/null; sudo launchctl bootstrap system /System/Library/LaunchDaemons/$j.plist 2>/dev/null
done
for j in $store_user; do launchctl enable gui/$U/$j 2>/dev/null; sudo launchctl enable user/$U/$j 2>/dev/null; done
sudo launchctl enable system/com.apple.appstored 2>/dev/null

ok=0; refused=()
for j in $user_jobs; do
  launchctl disable gui/$U/$j 2>/dev/null; sudo launchctl disable user/$U/$j 2>/dev/null
  sudo launchctl bootout gui/$U/$j 2>/dev/null; sudo launchctl bootout user/$U/$j 2>/dev/null
  ok=$((ok + 1))
done
for j in $system_jobs; do
  if sudo launchctl disable system/$j 2>/dev/null; then ok=$((ok + 1)); else refused+=$j; fi
  sudo launchctl bootout system/$j 2>/dev/null
done

# Spotlight: stop indexing every volume (mds stays enabled for apps and UserAccountUpdater;
# re-enable it for runtimes provisioned before this fix had mds disabled).
sudo launchctl enable system/com.apple.mds 2>/dev/null
sudo mdutil -a -i off >/dev/null 2>&1
# Ensure loginwindow never re-runs UserAccountUpdater on future boots if an earlier build killed it.
VER=$(defaults read /System/Library/CoreServices/SystemVersion ProductVersion 2>/dev/null)
BLD=$(defaults read /System/Library/CoreServices/SystemVersion ProductBuildVersion 2>/dev/null)
if [[ -n "$VER" && -n "$BLD" ]]; then
    defaults write com.apple.loginwindow BuildVersionStampAsString -string "$BLD"
    defaults write com.apple.loginwindow SystemVersionStampAsString -string "$VER"
    defaults write com.apple.loginwindow lastUpdatedBuildVersion -string "$BLD"
    defaults write com.apple.loginwindow lastUpdatedSystemVersion -string "$VER"
    defaults write com.apple.UserAccountUpdater lastUpdatedBuildVersion -string "$BLD"
    defaults write com.apple.UserAccountUpdater lastUpdatedSystemVersion -string "$VER"
fi
# No automatic update checks or downloads, no Time Machine prompts.
sudo defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticCheckEnabled -bool false
sudo defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticDownload -bool false
sudo defaults write /Library/Preferences/com.apple.SoftwareUpdate CriticalUpdateInstall -bool false
sudo defaults write /Library/Preferences/com.apple.SoftwareUpdate ConfigDataInstall -bool false
sudo defaults write /Library/Preferences/com.apple.commerce AutoUpdate -bool false
sudo defaults write /Library/Preferences/com.apple.TimeMachine DoNotOfferNewDisksForBackup -bool true 2>/dev/null
# No window open/close zoom (WSM crops each window into its own Windows window, where the zoom
# looks broken), no sleep of the display. In-app motion stays on: the stream
# runs at ~60 fps, so sheets, popovers, scrolling and web page animations look fluid, and with
# Reduce Motion on, sites that honour prefers-reduced-motion turned their animations off.
# (macOS may protect com.apple.universalaccess: this write is best effort; the offline setup writes it at first boot.)
# Transparency is no longer reduced here: it follows the user's setting (above, before the up-to-date check).
defaults write NSGlobalDomain NSAutomaticWindowAnimationsEnabled -bool false
defaults write NSGlobalDomain NSWindowResizeTime -float 0.001
defaults write com.apple.universalaccess reduceMotion -bool false 2>/dev/null
if [[ ! -e "$DESKTOP_MARKER" ]]; then
    defaults write com.apple.dock autohide -bool true
    defaults write com.apple.dock autohide-delay -float 86400
    defaults write com.apple.dock autohide-time-modifier -float 0
fi
defaults write com.apple.dock launchanim -bool false
defaults write com.apple.dock mineffect -string scale
sudo pmset -a displaysleep 0 sleep 0 disksleep 0 powernap 0 >/dev/null 2>&1
# Unified logging back at its default level (it was left at INFO, which keeps diagnosticd busy:
# ~10 % of a core with the iOS Simulator running).
sudo log config --mode "level:default" >/dev/null 2>&1
# No startup chime when the runtime boots (OpenCore and macOS both honour StartupMute); app
# sound is unaffected.
sudo nvram StartupMute=%01 2>/dev/null

# Nothing of macOS's own desktop may show up inside an app's window on Windows (WSM crops each
# window out of the runtime's screen): no desktop widgets, no "click wallpaper to reveal
# desktop" (a click in a window's transparent corner would slide every window away), no Stage
# Manager, no edge tiling, no hot corners (bottom-right opened Quick Note), no Tips banners.
defaults write com.apple.WindowManager StandardHideWidgets -bool true
defaults write com.apple.WindowManager StageManagerHideWidgets -bool true
defaults write com.apple.WindowManager EnableStandardClickToShowDesktop -bool false
defaults write com.apple.WindowManager GloballyEnabled -bool false
defaults write com.apple.WindowManager EnableTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTopTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTilingOptionAccelerator -bool false
for c in tl tr bl br; do defaults write com.apple.dock wvous-$c-corner -int 1; defaults write com.apple.dock wvous-$c-modifier -int 0; done
defaults write com.apple.dock show-recents -bool false
[[ -e "$DESKTOP_MARKER" ]] || defaults write com.apple.finder CreateDesktop -bool false # no desktop icons
defaults write NSGlobalDomain NSQuitAlwaysKeepsWindows -bool false
# macOS' own full screen moves an app into a Space of its own: every other window vanishes from
# Windows and the Dock and menu bar slide in over it (#156). WSM takes it out again with
# Control+Command+F, which Tahoe's own apps (Music) no longer have: give every app's
# "Enter/Exit Full Screen" menu item that shortcut (apps opened from now on).
defaults write NSGlobalDomain NSUserKeyEquivalents -dict-add "Enter Full Screen" "@^f" "Exit Full Screen" "@^f"
# Don't reopen at login the apps that were open at shutdown: they'd pop up on the Windows
# desktop by themselves. Apps open when the user opens them.
defaults write com.apple.loginwindow TALLogoutSavesState -bool false
defaults write com.apple.loginwindow LoginwindowLaunchesRelaunchApps -bool false
find ~/Library/Preferences/ByHost -name "com.apple.loginwindow.*.plist" -delete 2>/dev/null
pkill -x Tips 2>/dev/null
notify_on || killall NotificationCenter 2>/dev/null
killall Dock Finder WindowManager tipsd chronod Spotlight duetexpertd siriinferenced SoftwareUpdateNotificationManager photoanalysisd mediaanalysisd knowledge-agent suggestd triald SafariBookmarksSyncAgent 2>/dev/null

# Make the override database reach the disk before anything can power the runtime off.
sync; sleep 1; sync
on=$(launchctl print-disabled gui/$U 2>/dev/null | grep -c '=> disabled')
sudo mkdir -p /Library/WSM && echo $VERSION | sudo tee $STAMP >/dev/null && echo $SIP | sudo tee $SIP_STAMP >/dev/null && sync
echo "trim: v$VERSION applied ($ok jobs off, $on disabled in the session, SIP $SIP)"
(( ${#refused} )) && echo "trim: SIP kept: ${refused[*]} (turn SIP off in WSM's settings to stop them: docs/sip.md)"
exit 0
