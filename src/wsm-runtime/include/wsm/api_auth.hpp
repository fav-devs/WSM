#pragma once
// wsmd's API token (docs/architecture.md, "Talking to wsmd"). Every request to 127.0.0.1:17421 carries
//     Authorization: Bearer <64 hex digits>
// except the few public ones below. wsmd makes a new token each time it starts and writes it to
// %LOCALAPPDATA%\WSM\api-token, readable only by the signed-in user (and SYSTEM): the Manager, wsm.exe, wsmlaunch and
// the scripts read it from there. What it keeps out: other Windows accounts and their services, sandboxed processes
// (browser tabs, AppContainer apps) and any web page, which can reach 127.0.0.1 but can neither read the file nor
// set the header (wsmd answers no CORS preflight). Pure except the file part at the end (tests/wsm_api_auth_tests.cpp).
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace wsm::api_auth {

constexpr size_t kTokenChars = 64;   // 32 random bytes as lower-case hex

// The value of one header of a raw HTTP request ("" when absent). The name is matched without regard to case.
inline std::string header(const std::string& req, std::string_view name) {
    const size_t end = req.find("\r\n\r\n");
    const std::string_view head(req.data(), end == std::string::npos ? req.size() : end);
    size_t line = head.find("\r\n");                       // skip the request line
    while (line != std::string_view::npos) {
        const size_t start = line + 2;
        const size_t stop = head.find("\r\n", start);
        const std::string_view l = head.substr(start, stop == std::string_view::npos ? std::string_view::npos : stop - start);
        const size_t colon = l.find(':');
        if (colon == name.size()) {
            bool same = true;
            for (size_t i = 0; i < colon && same; ++i)
                same = std::tolower(static_cast<unsigned char>(l[i])) == std::tolower(static_cast<unsigned char>(name[i]));
            if (same) {
                std::string v(l.substr(colon + 1));
                v.erase(0, v.find_first_not_of(" \t"));
                while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
                return v;
            }
        }
        line = stop;
    }
    return {};
}

// 64 lower-case hex digits: anything else (an empty or damaged file) is never accepted, and never sent.
inline bool well_formed(std::string_view t) {
    if (t.size() != kTokenChars) return false;
    for (char c : t)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// Compares in time that depends only on the length of the expected token.
inline bool same_token(std::string_view given, std::string_view expected) {
    unsigned diff = given.size() == expected.size() ? 0u : 1u;
    for (size_t i = 0; i < expected.size(); ++i)
        diff |= static_cast<unsigned char>(i < given.size() ? given[i] : 0) ^ static_cast<unsigned char>(expected[i]);
    return diff == 0;
}

// The token a request presents: "Authorization: Bearer <token>" (the scheme in any case).
inline std::string presented(const std::string& req) {
    const std::string v = header(req, "authorization");
    if (v.size() < 7) return {};
    std::string scheme = v.substr(0, 7);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (scheme != "bearer ") return {};
    std::string t = v.substr(7);
    t.erase(0, t.find_first_not_of(' '));
    return t;
}

// Answered without the token: CORS preflights (refused anyway, wsmd sends no Access-Control-Allow-Origin), the
// liveness check, and app icons (the Manager's image controls load them by URL and can't add a header).
inline bool is_public(std::string_view method, std::string_view path) {
    if (method == "OPTIONS") return true;
    return method == "GET" && (path == "/api/health" || path == "/api/apps/icon");
}

// wsmd's check. With no usable token of its own (it couldn't make or save one) nothing private is answered.
inline bool allowed(std::string_view method, std::string_view path, const std::string& req, std::string_view token) {
    if (is_public(method, path)) return true;
    return well_formed(token) && same_token(presented(req), token);
}

// The header line a client adds to its request ("" without a usable token: the request then gets 401).
inline std::string header_line(std::string_view token) {
    return well_formed(token) ? "Authorization: Bearer " + std::string(token) + "\r\n" : std::string();
}

inline std::string unauthorized_body() {
    return "{\"ok\":false,\"code\":\"auth\",\"error\":\"This request needs WSM's access token: send Authorization: Bearer "
           "<the text in %LOCALAPPDATA%\\\\WSM\\\\api-token>. WSM makes a new one each time it starts.\"}";
}

inline std::string to_hex(const unsigned char* bytes, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) { out.push_back(digits[bytes[i] >> 4]); out.push_back(digits[bytes[i] & 15]); }
    return out;
}

// Trims what a token file holds (a trailing newline from an editor or Set-Content).
inline std::string trimmed(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    s.erase(0, s.find_first_not_of(" \t\r\n"));
    return s;
}

}  // namespace wsm::api_auth

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>

#include <filesystem>
#include <vector>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace wsm::api_auth {

// %LOCALAPPDATA%\WSM\api-token: per user, whatever WSM root a tool resolves.
inline std::filesystem::path token_path() {
    wchar_t local[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local))) return {};
    return std::filesystem::path(local) / L"WSM" / L"api-token";
}

// The current token, read fresh ("" when wsmd hasn't written one). Shares delete so wsmd can replace it meanwhile.
inline std::string read_token() {
    const auto p = token_path();
    if (p.empty()) return {};
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    char buf[256]; DWORD n = 0;
    const BOOL ok = ReadFile(f, buf, sizeof(buf), &n, nullptr);
    CloseHandle(f);
    if (!ok) return {};
    std::string t = trimmed(std::string(buf, n));
    return well_formed(t) ? t : std::string();
}

inline std::string make_token() {
    unsigned char b[kTokenChars / 2];
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return {};
    return to_hex(b, sizeof(b));
}

// This process's user as an SDDL SID string ("S-1-5-21-…").
inline std::wstring user_sid() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return {};
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    std::vector<unsigned char> buf(len ? len : 1);
    std::wstring out;
    if (len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) { out = s; LocalFree(s); }
    }
    CloseHandle(tok);
    return out;
}

// Writes the token so that only this user and SYSTEM can open it (a protected DACL: nothing inherited from the
// folder). Written to a temporary file with that DACL, then moved over the old one, so a reader never sees half a
// token and the old file's permissions never carry over.
inline bool write_token(const std::string& token, std::string& err) {
    if (!well_formed(token)) { err = "no token to write"; return false; }
    const auto p = token_path();
    if (p.empty()) { err = "no LOCALAPPDATA folder"; return false; }
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::wstring sid = user_sid();
    if (sid.empty()) { err = "couldn't read this user's SID (" + std::to_string(GetLastError()) + ")"; return false; }
    const std::wstring sddl = L"D:P(A;;FA;;;" + sid + L")(A;;FA;;;SY)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        err = "couldn't build the file's permissions (" + std::to_string(GetLastError()) + ")"; return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const std::filesystem::path tmp = p.parent_path() / (L"api-token." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(sd);
    if (f == INVALID_HANDLE_VALUE) { err = "couldn't create " + tmp.string() + " (" + std::to_string(GetLastError()) + ")"; return false; }
    const std::string text = token + "\n";
    DWORD wrote = 0;
    const bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &wrote, nullptr) && wrote == text.size() && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok) { DeleteFileW(tmp.c_str()); err = "couldn't write " + tmp.string(); return false; }
    // A reader that has the old file open without FILE_SHARE_DELETE holds the move up for a moment.
    for (int i = 0; i < 40; ++i) {
        if (MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        Sleep(50);
    }
    err = "couldn't replace " + p.string() + " (" + std::to_string(GetLastError()) + ")";
    DeleteFileW(tmp.c_str());
    return false;
}

}  // namespace wsm::api_auth
#endif
