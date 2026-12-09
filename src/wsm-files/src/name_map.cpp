#include "wsmfs/name_map.hpp"
#include <windows.h>
#include <algorithm>
#include <set>

namespace wsmfs {

bool utf8_to_utf16(const std::string& in, std::wstring& out) {
    out.clear();
    if (in.empty()) return true;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), int(in.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(n);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in.data(), int(in.size()), out.data(), n);
    // Lone surrogates survive MB_ERR_INVALID_CHARS never; NUL would break paths.
    return out.find(L'\0') == std::wstring::npos;
}
std::string utf16_to_utf8(const std::wstring& in) {
    if (in.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.data(), int(in.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, in.data(), int(in.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring to_nfc(const std::wstring& in) {
    if (in.empty()) return in;
    int n = NormalizeString(NormalizationC, in.c_str(), int(in.size()), nullptr, 0);
    if (n <= 0) return in;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::wstring out(n, L'\0');
        int got = NormalizeString(NormalizationC, in.c_str(), int(in.size()), out.data(), n);
        if (got > 0) { out.resize(got); return out; }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) break;
        n = -got;
    }
    return in;
}
std::wstring fold_key(const std::wstring& s) {
    if (s.empty()) return s;
    std::wstring out(s.size(), L'\0');
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), int(s.size()), out.data(), int(out.size()), nullptr, nullptr, 0);
    if (n <= 0) return s;
    out.resize(n);
    return out;
}

bool is_mac_metadata_name(const std::string& n) {
    static const char* const exact[] = {".DS_Store", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems",
                                        ".DocumentRevisions-V100", ".VolumeIcon.icns", ".localized", ".apdisk",
                                        ".com.apple.timemachine.donotpresent", ".PKInstallSandboxManager"};
    for (auto e : exact) if (n == e) return true;
    if (n.rfind(".wsmfs-", 0) == 0 && n.size() > 4 && n.compare(n.size() - 4, 4, ".tmp") == 0) return true;   // our own upload temp files
    return n.size() >= 2 && n[0] == '.' && n[1] == '_';        // AppleDouble sidecars
}

bool is_reserved_device_name(const std::wstring& name) {
    size_t dot = name.find(L'.');
    std::wstring stem = fold_key(name.substr(0, dot));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    if (stem == L"con" || stem == L"prn" || stem == L"aux" || stem == L"nul" || stem == L"conin$" || stem == L"conout$") return true;
    if (stem.size() == 4 && (stem.compare(0, 3, L"com") == 0 || stem.compare(0, 3, L"lpt") == 0) && stem[3] >= L'1' && stem[3] <= L'9') return true;
    return false;
}

static void put_escape(std::wstring& out, wchar_t c) {
    static const wchar_t hex[] = L"0123456789ABCDEF";
    out += kEscape; out += hex[(c >> 4) & 15]; out += hex[c & 15];
}

std::wstring escape_component(const std::wstring& name) {
    std::wstring out;
    out.reserve(name.size());
    for (size_t i = 0; i < name.size(); ++i) {
        wchar_t c = name[i];
        bool bad = c < 0x20 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'|' || c == L'?' ||
                   c == L'*' || c == L'\\' || c == L'/' || c == kEscape || c == 0x7F;
        if (c == kEscape) { out += kEscape; out += kEscape; }        // literal escape char -> doubled
        else if (bad) put_escape(out, c);
        else out += c;
    }
    if (!out.empty() && (out.back() == L'.' || out.back() == L' ')) {
        wchar_t last = out.back(); out.pop_back(); put_escape(out, last);
    }
    if (is_reserved_device_name(out)) {
        wchar_t first = out[0]; out.erase(0, 1);
        std::wstring head; put_escape(head, first); out = head + out;
    }
    return out;
}

bool unescape_component(const std::wstring& in, std::wstring& out) {
    out.clear();
    auto hexv = [](wchar_t c) -> int { return c >= L'0' && c <= L'9' ? c - L'0' : c >= L'A' && c <= L'F' ? c - L'A' + 10 : c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1; };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != kEscape) { out += in[i]; continue; }
        if (i + 1 < in.size() && in[i + 1] == kEscape) { out += kEscape; ++i; continue; }
        if (i + 2 >= in.size()) return false;
        int h = hexv(in[i + 1]), l = hexv(in[i + 2]);
        if (h < 0 || l < 0) return false;
        wchar_t c = wchar_t(h * 16 + l);
        if (c >= 0x80) return false;
        out += c; i += 2;
    }
    return true;
}

const char* skip_reason_name(SkipReason r) {
    switch (r) {
    case SkipReason::None: return "none"; case SkipReason::Hidden: return "hidden mac metadata";
    case SkipReason::InvalidUtf8: return "invalid UTF-8 name"; case SkipReason::PathTooLong: return "path too long for Windows";
    case SkipReason::CaseCollision: return "case-insensitive name collision"; case SkipReason::EmptyName: return "empty name";
    }
    return "?";
}

std::vector<MappedName> map_directory(const std::vector<std::string>& names, size_t local_dir_len, size_t max_path) {
    std::vector<MappedName> out;
    std::set<std::wstring> seen;
    for (const auto& n : names) {
        MappedName m; m.remote = n;
        if (n.empty()) { m.skip = SkipReason::EmptyName; out.push_back(std::move(m)); continue; }
        if (is_mac_metadata_name(n)) { m.skip = SkipReason::Hidden; out.push_back(std::move(m)); continue; }
        std::wstring w;
        if (!utf8_to_utf16(n, w)) { m.skip = SkipReason::InvalidUtf8; out.push_back(std::move(m)); continue; }
        m.local = escape_component(to_nfc(w));
        if (local_dir_len + 1 + m.local.size() > max_path) { m.skip = SkipReason::PathTooLong; m.local.clear(); out.push_back(std::move(m)); continue; }
        if (!seen.insert(fold_key(m.local)).second) { m.skip = SkipReason::CaseCollision; m.local.clear(); }
        out.push_back(std::move(m));
    }
    return out;
}

std::string local_to_remote_name(const std::wstring& local) {
    std::wstring raw;
    if (!unescape_component(local, raw)) return {};
    return utf16_to_utf8(raw);
}

}  // namespace wsmfs
