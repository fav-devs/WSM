#pragma once
// macOS gets this PC's time zone. Setup leaves it on US Pacific time, and macOS's own "set
// automatically" finds no location in a virtual Mac, so its clock was hours off everywhere else.
#include <windows.h>
#include <string>
#include <string_view>

namespace wsm::runtime {

// An IANA name such as "Asia/Bangkok". It goes into a guest command line, so nothing else may pass.
inline bool valid_timezone_name(std::string_view name) {
    if (name.empty() || name.size() > 64 || name.front() == '/' || name.back() == '/' || name.front() == '-') return false;
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '+' || c == '-')) return false;
    return true;
}

// The IANA name of a Windows zone ("SE Asia Standard Time") in a country ("TH"; may be empty).
// Empty when Windows has no ICU (before 1903) or doesn't know the zone.
inline std::string iana_timezone(const std::wstring& windows_zone, const std::string& country) {
    using Convert = int32_t(__cdecl*)(const wchar_t*, int32_t, const char*, wchar_t*, int32_t, int*);
    static const Convert convert = [] {
        HMODULE icu = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return icu ? reinterpret_cast<Convert>(GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID")) : nullptr;
    }();
    if (!convert || windows_zone.empty()) return {};
    wchar_t id[128]{};
    int status = 0;   // UErrorCode: above 0 is a failure
    const int32_t n = convert(windows_zone.c_str(), -1, country.empty() ? nullptr : country.c_str(), id, 127, &status);
    if (status > 0 || n <= 0 || n > 64) return {};
    std::string name;
    for (int32_t i = 0; i < n; ++i) { if (id[i] > 127) return {}; name += static_cast<char>(id[i]); }
    return valid_timezone_name(name) ? name : std::string();
}

inline std::string host_timezone() {
    DYNAMIC_TIME_ZONE_INFORMATION tz{};
    if (GetDynamicTimeZoneInformation(&tz) == TIME_ZONE_ID_INVALID) return {};
    wchar_t geo[16]{};
    std::string country;
    if (GetUserDefaultGeoName(geo, 16) == 3)   // two letters and the terminator; a region such as "001" isn't a country
        for (int i = 0; i < 2; ++i) country += static_cast<char>(geo[i]);
    return iana_timezone(tz.TimeZoneKeyName, country);
}

// Sets it inside macOS, once per zone: a zone the user picks in macOS stays until Windows' own
// zone changes. Empty when there is nothing safe to run.
// systemsetup refuses some names Windows gives (Asia/Saigon, America/Buenos_Aires, Etc/UTC) though
// macOS has their files: those are linked the way it does it.
inline std::string guest_timezone_command(const std::string& zone) {
    if (!valid_timezone_name(zone)) return {};
    return "m=~/Library/WSM/timezone; z=" + zone + "; "
           "[ x$(cat $m 2>/dev/null) = x$z ] && exit 0; [ -f /usr/share/zoneinfo/$z ] || exit 1; "
           "sudo -n defaults write /Library/Preferences/com.apple.timezone.auto Active -bool false; "
           "sudo -n systemsetup -settimezone $z >/dev/null 2>&1; "
           "case $(readlink /etc/localtime) in */zoneinfo/$z) ;; *) "
           "sudo -n ln -sfh /var/db/timezone/zoneinfo/$z /etc/localtime && notifyutil -p com.apple.system.timezone;; esac; "
           "case $(readlink /etc/localtime) in */zoneinfo/$z) mkdir -p ~/Library/WSM && echo $z > $m;; *) exit 1;; esac";
}

} // namespace wsm::runtime
