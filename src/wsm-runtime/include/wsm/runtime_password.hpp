#pragma once
#include <string>

namespace wsm::runtime {
bool read_runtime_password(const std::string& root, std::string& password, std::string& error);
bool change_runtime_password(const std::string& root, const std::string& password, std::string& error);
// True while an interrupted change left password.pending behind.
bool runtime_password_pending(const std::string& root);
// Asks macOS which password it accepts and keeps that one (needs the runtime awake).
bool reconcile_runtime_password(const std::string& root, std::string& error);

enum class AutoLogin {
    Ready,              // nothing was missing
    Restored,           // written again: macOS signs in at its next boot
    PasswordRejected,   // macOS has another password than WSM saved; nothing was changed
    Unavailable,        // macOS didn't answer, or it couldn't be written
};
// Checks what macOS needs to sign in by itself and writes back what is missing.
AutoLogin restore_auto_login(const std::string& root);
}
