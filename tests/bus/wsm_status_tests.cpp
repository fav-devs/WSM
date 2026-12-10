// wsm_status_tests.cpp - the cosmetic host status JSON for the Mac (wsm/devices/status/host_status.hpp).
#include <string>

#include "wsm/devices/status/host_status.hpp"
#include "test_util.hpp"

using namespace wsm::devices::status;

int main() {
    WifiStatus w;
    CHECK(status_json(w) == R"({"wifi":{"present":false,"connected":false,"ssid":"","signal":0,"ssid_private":false}})");
    w.present = w.connected = true;
    w.ssid = "Caf\xC3\xA9 \"5G\"\\";
    w.signal = 140;
    CHECK(status_json(w) == "{\"wifi\":{\"present\":true,\"connected\":true,\"ssid\":\"Caf\xC3\xA9 \\\"5G\\\"\\\\\",\"signal\":100,\"ssid_private\":false}}");
    const uint8_t raw[] = {'H', 'o', 'm', 'e', 0xFF, 0xC0, 0x80, 0x01, 0xE2, 0x82};   // junk bytes, a control char, a cut-off sequence
    std::string s = sanitize_ssid(raw, sizeof(raw));
    CHECK(s == "Home\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\x01\xEF\xBF\xBD\xEF\xBF\xBD");
    CHECK(json_string(s).find("\\u0001") != std::string::npos);
    uint8_t long_ssid[40];
    for (auto& c : long_ssid) c = 'a';
    CHECK_EQ(sanitize_ssid(long_ssid, sizeof(long_ssid)).size(), size_t{32});
    return finish("wsm_status_tests");
}
