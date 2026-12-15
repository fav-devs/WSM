#pragma once
// host_status.hpp - the cosmetic host status the Mac can show (docs/virtual-devices.md, "Wi-Fi"): the Windows PC's
// Wi-Fi network and signal, sent as WSMBUS_STATUS_JSON on a STATUS bus channel. Nothing networks through it: the Mac's
// traffic still goes through QEMU's virtual Ethernet; this only lets a Mac menu-bar item say what Windows is on.
// Pure C++20 (tested on Linux); the Windows reader is wifi_status.cpp.
#include <cstdint>
#include <cstdio>
#include <string>

#include "../../bus/wsm_bus_devices.h"

namespace wsm::devices::status {

struct WifiStatus {
    bool present = false;     // the PC has a Wi-Fi adapter
    bool connected = false;
    std::string ssid;         // empty when Windows does not allow WSM to read it (location permission, 24H2+)
    int signal = 0;           // 0..100 (Windows' signal quality)
    bool ssid_hidden_by_privacy = false;
};

inline std::string json_string(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
    return o + "\"";
}

// SSIDs are up to 32 arbitrary bytes: invalid UTF-8 is replaced so the JSON stays valid for the Mac's parser.
inline std::string sanitize_ssid(const uint8_t* p, size_t n) {
    std::string o;
    if (n > 32) n = 32;
    for (size_t i = 0; i < n;) {
        uint8_t c = p[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        bool ok = len && i + len <= n;
        for (size_t k = 1; ok && k < len; k++) ok = (p[i + k] & 0xC0) == 0x80;
        if (ok && len == 2 && c < 0xC2) ok = false;   // overlong
        if (ok) { o.append(reinterpret_cast<const char*>(p + i), len); i += len; }
        else { o += "\xEF\xBF\xBD"; i++; }
    }
    return o;
}

inline std::string status_json(const WifiStatus& w) {
    std::string o = "{\"wifi\":{\"present\":";
    o += w.present ? "true" : "false";
    o += ",\"connected\":";
    o += w.connected ? "true" : "false";
    o += ",\"ssid\":" + json_string(w.ssid);
    o += ",\"signal\":" + std::to_string(w.signal < 0 ? 0 : w.signal > 100 ? 100 : w.signal);
    o += ",\"ssid_private\":";
    o += w.ssid_hidden_by_privacy ? "true" : "false";
    o += "}}";
    return o.size() <= 4096 ? o : std::string("{}");
}

#ifdef _WIN32
// Native Wifi API, read-only (wifi_status.cpp). Cheap enough to call every few seconds.
WifiStatus read_wifi_status();
#endif

} // namespace wsm::devices::status
