#pragma once
#include <cstdint>

namespace wsm::runtime {
enum class SetupAssistantStep { Unknown, Country, Update, Account, AccountMenu, AccountConfirm, AgeRange, AppleAccount, FileVault, FileVaultConfirm, Welcome, WelcomePending, Analytics };
struct SetupAssistantAction { SetupAssistantStep step = SetupAssistantStep::Unknown; int x = 0, y = 0; };
// Only recognize known setup screens; unknown screens must never cause an automatic click.
SetupAssistantAction recognize_setup_assistant(const uint8_t* rgb, int width, int height);
// Any screen with Setup Assistant's centered white card (also screens and languages without a
// template). Read-only evidence: never a reason to click.
bool setup_assistant_card_visible(const uint8_t* rgb, int width, int height);
// Recovery's language picker with its first row (English) selected; x and y are its Continue
// arrow, 0..32767 like SetupAssistantAction. Recovery has no menu bar until it is answered.
struct RecoveryLanguagePicker { bool visible = false; int x = 0, y = 0; };
RecoveryLanguagePicker find_recovery_language_picker(const uint8_t* rgb, int width, int height);
// Recovery's main window (Restore, Reinstall, Web Browser, Disk Utility), with nothing over it.
// macOS hides it while Terminal is open. Read-only evidence: never a reason to click.
bool recovery_window_visible(const uint8_t* rgb, int width, int height);
// Read-only states have no safe button and must never result in a mouse click.
inline bool setup_action_clickable(SetupAssistantStep step) {
    return step != SetupAssistantStep::Unknown && step != SetupAssistantStep::Country && step != SetupAssistantStep::WelcomePending;
}
inline bool welcome_restart_due(bool new_install, bool already_attempted, int stable_seconds) {
    return new_install && !already_attempted && stable_seconds >= 120;
}
// Recover a first sign-in stall when WSM's SSH account and passwordless sudo already work
// (meaning offline setup succeeded), but macOS has not reached a signed-in Finder desktop
// and no recognised clickable Setup Assistant prompt has made progress for 180 s (or
// WelcomePending has been stable for 120 s). Strictly bounded to one graceful restart on a new install.
inline bool first_sign_in_restart_due(bool new_install, bool already_attempted,
                                      int welcome_pending_seconds, int ssh_stalled_seconds) {
    return welcome_restart_due(new_install, already_attempted, welcome_pending_seconds) ||
           (new_install && !already_attempted && ssh_stalled_seconds >= 180);
}
// The login window without a session for a minute: check that automatic login is still set up. Also
// on a retry, when the restarts above no longer happen (#324).
inline bool auto_login_check_due(bool already_checked, bool at_login_window, int stalled_seconds) {
    return !already_checked && at_login_window && stalled_seconds >= 60;
}
// Automatic login is set up, but macOS only uses it at boot: still at the login window, restart once.
inline bool auto_login_restart_due(bool auto_login_ready, bool already_restarted, bool at_login_window,
                                   int stalled_seconds, int limit_seconds) {
    return auto_login_ready && !already_restarted && at_login_window && stalled_seconds >= limit_seconds;
}
}
