#!/bin/bash
# WSM macOS 27 (Liberator/a2x) performance profile, run inside 27 as an admin over SSH (bash).
# Idempotent: running it again changes nothing. Undo: copy the disabled*.plist.pre-perf backups back.
# Measured on the test VM (G:, 5400 rpm HDD): full GPU desktop 1072 s -> 763 s after the service trim.
# Every translated process costs launchd work and cold disk reads, so 27 starts as little as a dev VM needs.
# Kept on purpose: iMessage/FaceTime (identityservicesd, imagent, imtransferagent, IMDPersistenceAgent,
# callservicesd, cdpd, apsd, cloudd), launchservices, tcc, secd, iconservices, mds (disabling it deadlocks
# first login), nsurlsessiond, usbmuxd (iOS devices for Xcode), FileProvider, sharingd, Safari services.
set -u
LD=/private/var/db/com.apple.xpc.launchd
sudo cp -n $LD/disabled.plist $LD/disabled.plist.pre-perf 2>/dev/null || true
sudo cp -n $LD/disabled.501.plist $LD/disabled.501.plist.pre-perf 2>/dev/null || true

SYS="com.apple.AirPlayXPCHelper com.apple.AmbientDisplayAgent com.apple.AppSSODaemon
com.apple.AssetCacheLocatorService com.apple.AssetCacheManagerService com.apple.GameController.gamecontrollerd
com.apple.PerfPowerServices com.apple.PerfPowerTelemetryClientRegistrationService com.apple.ReportMemoryException
com.apple.WirelessRadioManager com.apple.accessoryupdaterd com.apple.analyticsd com.apple.aned
com.apple.attentionawarenessd com.apple.cloudtelemetryd com.apple.cmio.uvcassistantextension
com.apple.cmio.videodriverkithostextension com.apple.corespeechd_system com.apple.countryd
com.apple.diagnosticservicesd com.apple.findmy.findmybeaconingd com.apple.gamepolicyd
com.apple.managedappdistributiond com.apple.modelcatalogd com.apple.modelmanagerd com.apple.nearbyd com.apple.nfcd
com.apple.osanalytics.osanalyticshelper com.apple.rtcreportingd com.apple.symptomsd-diag
com.apple.systemstats.analysis com.apple.triald.system com.apple.uarpassetmanagerd com.apple.uarpd
com.apple.wifip2pd com.apple.remotemanagementd com.apple.mobile.softwareupdated com.apple.softwareupdated
com.apple.suhelperd com.apple.spindump com.apple.coresymbolicationd
com.apple.audiomxd"
# audiomxd: 2.6 min of translated CPU per boot; coreaudiod keeps the sound device working without it.

USR="com.apple.AMPDeviceDiscoveryAgent com.apple.AirPlayUIAgent com.apple.BTServer.cloudpairing
com.apple.CampoRemoteService com.apple.CommCenter com.apple.GenerativeFunctions.agentstored
com.apple.ModelCatalogAgent com.apple.ScreenTimeSettingsAgent com.apple.SoftwareUpdateNotificationManager
com.apple.StatusKitAgent com.apple.ThreadCommissionerService com.apple.accessibility.axassetsd
com.apple.accessibility.heard com.apple.amsengagementd com.apple.analyticsagent com.apple.ap.promotedcontentd
com.apple.appplaceholdersyncd com.apple.askpermissiond com.apple.assessmentagent com.apple.assistant_cdmd
com.apple.calaccessd com.apple.campo com.apple.chronod com.apple.ciphermld com.apple.cksharingmanagementd
com.apple.cmfsyncagent com.apple.cmio.ContinuityCaptureAgent com.apple.communicationtrustd
com.apple.contacts.donation-agent com.apple.diagnostics_agent com.apple.dmd com.apple.duetexpertd
com.apple.financed com.apple.frauddefensed com.apple.geoanalyticsd com.apple.homed com.apple.homeeventsd
com.apple.icdd com.apple.intelligencecontextd com.apple.intelligentroutingd com.apple.jetpackassetd
com.apple.knowledgeconstructiond com.apple.linkd com.apple.liveactivitiesd com.apple.milod com.apple.mlhostd
com.apple.mobiletimerd com.apple.ndoagent com.apple.passd com.apple.rapportd com.apple.remindd
com.apple.replicatord com.apple.routined com.apple.sirittsd com.apple.sociallayerd
com.apple.spotlightknowledged.updater com.apple.videoconference.camera com.apple.visualintelligenced
com.apple.voicebankingd com.apple.corespeechd com.apple.corespotlightd com.apple.ReportCrash"

for l in $SYS; do sudo launchctl disable system/$l; done
U=$(id -u wsm)
for l in $USR; do sudo launchctl disable gui/$U/$l; done
# Messages, FaceTime, iCloud and the App Store stay available (people sign in to them in the VM):
# make sure an older trim didn't leave their services off. Up to 0.2.8 this profile switched off the
# five of the last line, which verify an Apple Account's iCloud data and App Store sign-in (#261).
KEEP="com.apple.identityservicesd com.apple.imagent com.apple.imcore.imtransferagent
com.apple.imdpersistence.IMDPersistenceAgent com.apple.telephonyutilities.callservicesd com.apple.cdpd
com.apple.SecureBackupDaemon com.apple.amsaccountsd com.apple.syncdefaultsd com.apple.transparencyd com.apple.commerce"
for l in $KEEP; do sudo launchctl enable gui/$U/$l; done
echo "disabled: system $(sudo launchctl print-disabled system | grep -c '=> disabled'), user $(sudo launchctl print-disabled gui/$U | grep -c '=> disabled')"

# Other APFS volumes on the same disk (26's, a work disk) are not mounted by 27: no Spotlight or fseventsd
# work on them at boot. 27's /etc/fstab lives on 27's Data volume and does not touch 26.
for v in /Volumes/*; do
    case "$v" in "/Volumes/macOS 27"*) continue ;; esac
    u=$(diskutil info "$v" 2>/dev/null | awk -F': *' '/Volume UUID/{print $2}')
    [ -n "$u" ] && ! grep -q "$u" /etc/fstab 2>/dev/null && echo "UUID=$u none apfs rw,noauto" | sudo tee -a /etc/fstab >/dev/null
done
echo "fstab:"; cat /etc/fstab 2>/dev/null
# Tried and dropped: BootCache prefetch (BootCacheControl, arm64e and 26's x86_64 alike, segfaults on 27;
# virtio disks also report Solid State, where BootCache does not prefetch), a lower a2x hot threshold
# (ARM2X86_SLOTS_HOT: no measurable change), cache.no-flush on the host (no measurable change).

# Sign-in reopens whatever was open at the last shutdown (Terminal, Safari, System Information...), each
# one translated and started while the desktop is still coming up. WSM opens Mac apps itself: don't.
sudo -u wsm defaults write com.apple.loginwindow TALLogoutSavesState -bool false
sudo -u wsm defaults write com.apple.loginwindow LoginwindowLaunchesRelaunchApps -bool false
sudo -u wsm defaults write NSGlobalDomain NSQuitAlwaysKeepsWindows -bool false
sudo rm -rf /Users/wsm/Library/Saved\ Application\ State/* 2>/dev/null
# Measured 2026-12-12 on an SSD: WindowServer waits 240 s in IOKitWaitQuiet at every boot, because the
# translated kernelmanagerd never checks in and the IOKit root stays busy. 26's x86_64 kernelmanagerd in
# its place makes 27 restart every minute: not used.
