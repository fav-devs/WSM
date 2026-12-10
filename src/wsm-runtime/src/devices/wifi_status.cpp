// wifi_status.cpp - the PC's Wi-Fi state for the cosmetic Mac status item (include/wsm/devices/status/host_status.hpp).
// Read-only Native Wifi API; never scans, never changes anything.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wlanapi.h>

#include "wsm/devices/status/host_status.hpp"

namespace wsm::devices::status {

WifiStatus read_wifi_status() {
    WifiStatus st;
    DWORD ver = 0;
    HANDLE h = nullptr;
    if (WlanOpenHandle(2, nullptr, &ver, &h) != ERROR_SUCCESS) return st;
    WLAN_INTERFACE_INFO_LIST* list = nullptr;
    if (WlanEnumInterfaces(h, nullptr, &list) == ERROR_SUCCESS && list) {
        st.present = list->dwNumberOfItems > 0;
        for (DWORD i = 0; i < list->dwNumberOfItems && !st.connected; i++) {
            const WLAN_INTERFACE_INFO& itf = list->InterfaceInfo[i];
            if (itf.isState != wlan_interface_state_connected) continue;
            DWORD size = 0;
            WLAN_CONNECTION_ATTRIBUTES* a = nullptr;
            DWORD rc = WlanQueryInterface(h, &itf.InterfaceGuid, wlan_intf_opcode_current_connection, nullptr, &size,
                                          reinterpret_cast<void**>(&a), nullptr);
            if (rc == ERROR_SUCCESS && a) {
                st.connected = true;
                st.signal = static_cast<int>(a->wlanAssociationAttributes.wlanSignalQuality);
                const DOT11_SSID& s = a->wlanAssociationAttributes.dot11Ssid;
                st.ssid = sanitize_ssid(s.ucSSID, s.uSSIDLength);
                WlanFreeMemory(a);
            } else if (rc == ERROR_ACCESS_DENIED) {
                // Windows 11 24H2+: the connection details need location access for desktop apps.
                st.connected = true;
                st.ssid_hidden_by_privacy = true;
            }
        }
        WlanFreeMemory(list);
    }
    WlanCloseHandle(h, nullptr);
    return st;
}

} // namespace wsm::devices::status
