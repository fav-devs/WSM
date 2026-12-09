#include "wsm/session_secret.hpp"
#include "wsm/full_session.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace wsm::runtime::fullsession {
namespace {
const char kEntropy[] = "WSM full session account v1";
DATA_BLOB blob(const void* p, size_t n) { DATA_BLOB b; b.pbData = const_cast<BYTE*>(static_cast<const BYTE*>(p)); b.cbData = static_cast<DWORD>(n); return b; }
}

bool secure_random(uint8_t* buf, size_t n) {
    return BCryptGenRandom(nullptr, buf, static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}

std::string secret_path(const std::string& root) { return root + "/runtime/config/full-session/password.dpapi"; }

bool password_exists(const std::string& root) {
    std::error_code ec;
    return std::filesystem::is_regular_file(secret_path(root), ec);
}

bool store_password(const std::string& root, const std::string& password, std::string& err) {
    if (!plausible_password(password)) { err = "The password is not usable."; return false; }
    DATA_BLOB in = blob(password.data(), password.size()), ent = blob(kEntropy, sizeof(kEntropy) - 1), out{};
    if (!CryptProtectData(&in, L"WSM full session", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        err = "Windows could not protect the password."; return false;
    }
    const std::string path = secret_path(root), tmp = path + ".tmp";
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    bool ok = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(out.pbData), out.cbData);
        ok = static_cast<bool>(f);
    }
    LocalFree(out.pbData);
    if (ok) ok = MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) { DeleteFileA(tmp.c_str()); err = "The password could not be saved."; }
    return ok;
}

bool load_password(const std::string& root, std::string& password, std::string& err) {
    std::ifstream f(secret_path(root), std::ios::binary);
    if (!f) { err = "No full-session password is saved on this PC."; return false; }
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.empty() || data.size() > 4096) { err = "The saved password is damaged."; return false; }
    DATA_BLOB in = blob(data.data(), data.size()), ent = blob(kEntropy, sizeof(kEntropy) - 1), out{};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        err = "The saved password can only be read by the Windows user that created it."; return false;
    }
    password.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    if (!plausible_password(password)) { password.clear(); err = "The saved password is damaged."; return false; }
    return true;
}

bool delete_password(const std::string& root) {
    std::error_code ec;
    return std::filesystem::remove(secret_path(root), ec);
}

std::string new_password() { return generate_password(secure_random); }
}
