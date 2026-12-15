#!/bin/sh
# Creates (or repairs) the dedicated macOS account of WSM's "full session" and prepares it so that its
# first login goes straight to the desktop. Runs as the rootless user over ssh with passwordless sudo,
# delivered on stdin by wsmd, which prepends these variables (the password only ever as base64 text):
#   WSM_FS_USER   account short name (validated by wsmd: [a-z][a-z0-9_]{0,30}, never "wsm")
#   WSM_FS_FULL   full name shown at the login window
#   WSM_FS_PW_B64 base64 of the generated password
#   WSM_FS_ADMIN  1 = administrator, 0 = standard
#   WSM_FS_LANG / WSM_FS_LOCALE / WSM_FS_TZ / WSM_FS_KBD_ID / WSM_FS_KBD_NAME   optional (may be empty)
# Idempotent. Never touches the rootless account, never prints the password. Exit: 0 ok,
# 21 sudo missing, 22 account could not be created, 23 password could not be set, 24 home directory,
# 25 an account of that name exists that WSM didn't make (it is left alone).
set -u
U=$WSM_FS_USER
[ "$U" != wsm ] && [ "$U" != root ] || exit 22
sudo -n /usr/bin/true >/dev/null 2>&1 || exit 21
PW=$(printf %s "$WSM_FS_PW_B64" | /usr/bin/base64 -D) || exit 23

# Ours if WSM marked it when making it, or (accounts older than the mark) it takes the password WSM generated.
MARK=/var/db/wsm-fullsession-$U
if /usr/bin/dscl . -read "/Users/$U" UniqueID >/dev/null 2>&1; then
  [ -e "$MARK" ] || sudo -n /usr/bin/dscl . -authonly "$U" "$PW" >/dev/null 2>&1 || exit 25
else
  # sysadminctl run as root creates the record; it prints a harmless -14120 about the secure token
  # (a standard FileVault-less runtime does not need one) and does not create the home directory.
  sudo -n /usr/sbin/sysadminctl -addUser "$U" -fullName "$WSM_FS_FULL" -password "$PW" \
       -home "/Users/$U" -shell /bin/zsh >/dev/null 2>&1
  /usr/bin/dscl . -read "/Users/$U" UniqueID >/dev/null 2>&1 || exit 22
fi
sudo -n /usr/bin/touch "$MARK"
# The password always matches the one WSM stores (also repairs an account whose secret was lost).
if ! sudo -n /usr/bin/dscl . -authonly "$U" "$PW" >/dev/null 2>&1; then
  sudo -n /usr/bin/dscl . -passwd "/Users/$U" "$PW" || exit 23
  sudo -n /usr/bin/dscl . -authonly "$U" "$PW" >/dev/null 2>&1 || exit 23
fi
# Administrator or standard, as the setting says.
if [ "${WSM_FS_ADMIN:-0}" = 1 ]; then
  sudo -n /usr/sbin/dseditgroup -o edit -a "$U" -t user admin >/dev/null 2>&1
else
  sudo -n /usr/sbin/dseditgroup -o edit -d "$U" -t user admin >/dev/null 2>&1
fi
[ -d "/Users/$U" ] || sudo -n /usr/sbin/createhomedir -c -u "$U" >/dev/null 2>&1
[ -d "/Users/$U" ] || exit 24
H=/Users/$U
sudo -n /bin/mkdir -p "$H/Library/Preferences"

VER=$(/usr/bin/sw_vers -productVersion); BLD=$(/usr/bin/sw_vers -buildVersion)
SA=$H/Library/Preferences/com.apple.SetupAssistant
# Setup Assistant's per-account pages. The set is the one the rootless account has after its own setup.
for k in DidSeeAccessibility DidSeeActivationLock DidSeeAgeRange DidSeeAnalytics DidSeeAppStore DidSeeAppearance \
         DidSeeAppearanceSetup DidSeeApplePaySetup DidSeeAutoUpdatePrompt DidSeeAvatarSetup DidSeeCloudSetup \
         DidSeeCrashReporter DidSeeDiagnostics DidSeeDiskEncryption DidSeeFileVault DidSeeIntelligence \
         DidSeeLockdownMode DidSeePrivacy DidSeeSafety DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup \
         DidSeeSyncSetup2 DidSeeTermsOfAddress DidSeeTouchIDSetup DidSeeTrueTone DidSeeWallpaper \
         DidSeeiCloudLoginForStorageServices; do
  sudo -n /usr/bin/defaults write "$SA" "$k" -bool true
done
for k in DidSeeNewFeaturesProductVersion LastSeenCloudProductVersion LastSeenDiagnosticsProductVersion \
         LastSeenSiriProductVersion LastSeenSyncProductVersion; do
  sudo -n /usr/bin/defaults write "$SA" "$k" -string "$VER"
done
sudo -n /usr/bin/defaults write "$SA" LastSeenBuddyBuildVersion -string "$BLD"
sudo -n /usr/bin/defaults write "$SA" MiniBuddyLaunchReason -int 0
sudo -n /usr/bin/defaults write "$SA" MiniBuddyShouldLaunchToResumeSetup -bool false

# Language / region / keyboard from Windows (all optional).
GP=$H/Library/Preferences/.GlobalPreferences
if [ -n "${WSM_FS_LANG:-}" ]; then
  sudo -n /usr/bin/defaults write "$GP" AppleLanguages -array "$WSM_FS_LANG"
fi
if [ -n "${WSM_FS_LOCALE:-}" ]; then
  sudo -n /usr/bin/defaults write "$GP" AppleLocale -string "$WSM_FS_LOCALE"
fi
if [ -n "${WSM_FS_KBD_ID:-}" ]; then
  HI=$H/Library/Preferences/com.apple.HIToolbox
  sudo -n /usr/bin/defaults write "$HI" AppleCurrentKeyboardLayoutInputSourceID -string "$WSM_FS_KBD_ID"
  sudo -n /usr/bin/defaults write "$HI" AppleSelectedInputSources -array \
       "<dict><key>InputSourceKind</key><string>Keyboard Layout</string><key>KeyboardLayout Name</key><string>${WSM_FS_KBD_NAME:-U.S.}</string></dict>"
  sudo -n /usr/bin/defaults write "$HI" AppleEnabledInputSources -array \
       "<dict><key>InputSourceKind</key><string>Keyboard Layout</string><key>KeyboardLayout Name</key><string>${WSM_FS_KBD_NAME:-U.S.}</string></dict>"
fi
# The time zone is a machine setting: set it once, from Windows, when it differs.
if [ -n "${WSM_FS_TZ:-}" ] && [ "$(sudo -n /usr/sbin/systemsetup -gettimezone 2>/dev/null | sed 's/.*: //')" != "$WSM_FS_TZ" ]; then
  sudo -n /usr/sbin/systemsetup -settimezone "$WSM_FS_TZ" >/dev/null 2>&1
fi
sudo -n /usr/sbin/chown -R "$U":staff "$H/Library"
# A Mac desktop for a person: Dock visible, Finder desktop icons on (the rootless user's tweaks are NOT copied).
exit 0
