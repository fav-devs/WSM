#pragma once
// Who answers on WSM's port. A plain connect() to 127.0.0.1:17421 also succeeds when another
// program listens there, so WSM took that program for its own service, never started wsmd and
// showed the browser's "didn't send any data" page (#258).
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>

#include <string>
#include <vector>

#pragma comment(lib, "iphlpapi.lib")

namespace wsm::runtime {

inline constexpr unsigned short kServicePort = 17421;
inline constexpr const wchar_t* kServiceExe = L"wsmd.exe";

// File name of a process ("360tray.exe"), or "". A snapshot, not OpenProcess: that one is refused
// for a protected or elevated program, the very kind that tends to sit on the port.
inline std::wstring process_file_name(DWORD pid) {
    std::wstring name;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return name;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    if (Process32FirstW(snap, &e)) do {
        if (e.th32ProcessID == pid) { name = e.szExeFile; break; }
    } while (Process32NextW(snap, &e));
    CloseHandle(snap);
    return name;
}

// Processes a connection to 127.0.0.1:port can reach: listening on 127.0.0.1 or on every address.
inline std::vector<DWORD> port_listeners(unsigned short port) {
    std::vector<DWORD> pids;
    std::vector<unsigned char> buf;
    DWORD size = 0, rc = ERROR_INSUFFICIENT_BUFFER;
    for (int i = 0; i < 5 && rc == ERROR_INSUFFICIENT_BUFFER; ++i) {   // the table can grow in between
        buf.resize(size);
        rc = GetExtendedTcpTable(buf.empty() ? nullptr : buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    }
    if (rc != NO_ERROR || buf.empty()) return pids;
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) != port) continue;
        if (row.dwLocalAddr == htonl(INADDR_LOOPBACK) || row.dwLocalAddr == htonl(INADDR_ANY)) pids.push_back(row.dwOwningPid);
    }
    return pids;
}

// Is `exe` listening on the port? Windows gives a connection to 127.0.0.1 to the program bound to
// exactly that address, so wsmd is reached even while another one listens on 0.0.0.0.
inline bool service_listening(unsigned short port = kServicePort, const wchar_t* exe = kServiceExe) {
    for (DWORD pid : port_listeners(port))
        if (_wcsicmp(process_file_name(pid).c_str(), exe) == 0) return true;
    return false;
}

// What to tell the user when wsmd couldn't start because of another program on its port, or ""
// when none is in the way.
inline std::wstring port_conflict_message(unsigned short port = kServicePort, const wchar_t* exe = kServiceExe) {
    for (DWORD pid : port_listeners(port)) {
        const std::wstring name = process_file_name(pid);
        if (_wcsicmp(name.c_str(), exe) == 0) continue;
        return L"WSM couldn't start because another program is using port " + std::to_wstring(port) + L" on this PC:\n\n" +
               (name.empty() ? L"Process" : name) + L" (process ID " + std::to_wstring(pid) +
               L")\n\nClose that program, then open WSM again.";
    }
    return {};
}

}  // namespace wsm::runtime
