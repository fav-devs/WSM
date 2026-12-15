#pragma once
// Secret of the full-session macOS account: random generation and Windows-only storage (DPAPI, current user).
// The password is never logged, never in a command line, never in the HTTP API; the Manager reads it natively.
#include <cstddef>
#include <cstdint>
#include <string>

namespace wsm::runtime::fullsession {
bool secure_random(uint8_t* buf, size_t n);                         // BCryptGenRandom
std::string secret_path(const std::string& wsm_root);               // <root>\runtime\config\full-session\password.dpapi
bool password_exists(const std::string& wsm_root);
bool store_password(const std::string& wsm_root, const std::string& password, std::string& err);
bool load_password(const std::string& wsm_root, std::string& password, std::string& err);
bool delete_password(const std::string& wsm_root);
std::string new_password();                                         // generate_password(secure_random)
}
