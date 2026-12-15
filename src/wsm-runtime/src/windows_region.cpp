// Language, region, keyboard and time zone of the Windows user, as macOS names them (for the full-session account).
#include "wsm/full_session_ctl.hpp"
#include <windows.h>
#include <cctype>

namespace wsm::runtime::fullsession {
namespace {
std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}
bool safe_tag(const std::string& s) {
    if (s.empty() || s.size() > 20) return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
    return true;
}
struct Kbd { WORD langid; const char* id; const char* name; };
const Kbd kKeyboards[] = {
    {0x0409, "com.apple.keylayout.US", "U.S."},          {0x0809, "com.apple.keylayout.British", "British"},
    {0x0407, "com.apple.keylayout.German", "German"},    {0x040C, "com.apple.keylayout.French", "French"},
    {0x0C0A, "com.apple.keylayout.Spanish", "Spanish"},  {0x040A, "com.apple.keylayout.Spanish-ISO", "Spanish - ISO"},
    {0x0410, "com.apple.keylayout.Italian", "Italian"},  {0x0816, "com.apple.keylayout.Portuguese", "Portuguese"},
    {0x0416, "com.apple.keylayout.Brazilian", "Brazilian"}, {0x0413, "com.apple.keylayout.Dutch", "Dutch"},
    {0x041D, "com.apple.keylayout.Swedish", "Swedish"},  {0x0406, "com.apple.keylayout.Danish", "Danish"},
    {0x0414, "com.apple.keylayout.Norwegian", "Norwegian"}, {0x040B, "com.apple.keylayout.Finnish", "Finnish"},
    {0x0415, "com.apple.keylayout.Polish", "Polish"},    {0x0405, "com.apple.keylayout.Czech", "Czech"},
    {0x0419, "com.apple.keylayout.Russian", "Russian"},  {0x0C0C, "com.apple.keylayout.CanadianFrench-CSA", "Canadian French - CSA"},
    {0x1009, "com.apple.keylayout.Canadian", "Canadian English"}, {0x0807, "com.apple.keylayout.SwissGerman", "Swiss German"},
    {0x0C09, "com.apple.keylayout.Australian", "Australian"}, {0x1809, "com.apple.keylayout.Irish", "Irish"},
};
}

RegionInfo windows_region() {
    RegionInfo r;
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH)) {
        const std::string loc = utf8(name);                    // "en-GB"
        if (safe_tag(loc)) {
            r.lang = loc;
            r.locale = loc;
            for (char& c : r.locale) if (c == '-') c = '_';
        }
    }
    const WORD lang = LOWORD(reinterpret_cast<UINT_PTR>(GetKeyboardLayout(0)));
    for (const Kbd& k : kKeyboards) if (k.langid == lang) { r.kbd_id = k.id; r.kbd_name = k.name; break; }
    // IANA time zone through ICU (Windows 10 1703+): ucal_getTimeZoneIDForWindowsID.
    DYNAMIC_TIME_ZONE_INFORMATION tz{};
    if (GetDynamicTimeZoneInformation(&tz) != TIME_ZONE_ID_INVALID && tz.TimeZoneKeyName[0]) {
        if (HMODULE icu = LoadLibraryW(L"icu.dll")) {
            using Fn = int32_t(__cdecl*)(const wchar_t*, int32_t, const char*, wchar_t*, int32_t, int*);
            Fn fn = nullptr;
            for (int v = 90; v >= 50 && !fn; --v) {
                char sym[64]; wsprintfA(sym, "ucal_getTimeZoneIDForWindowsID_%d", v);
                fn = reinterpret_cast<Fn>(GetProcAddress(icu, sym));
            }
            if (!fn) fn = reinterpret_cast<Fn>(GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID"));
            if (fn) {
                wchar_t out[128]{}; int status = 0;
                const int32_t n = fn(tz.TimeZoneKeyName, -1, nullptr, out, 127, &status);
                if (status <= 0 && n > 0) {
                    const std::string z = utf8(out);
                    bool ok = !z.empty();
                    for (unsigned char c : z) if (!(std::isalnum(c) || c == '/' || c == '_' || c == '-' || c == '+')) ok = false;
                    if (ok) r.tz = z;
                }
            }
            FreeLibrary(icu);
        }
    }
    return r;
}
}
