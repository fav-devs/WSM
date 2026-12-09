// wsm-netbridge: puts the Mac's LAN network card on a real PC adapter.
//
//   QEMU (-netdev dgram, UDP on 127.0.0.1)  <->  this process  <->  Npcap  <->  Ethernet / Wi-Fi adapter
//
// No driver of WSM's own: Npcap is a free, third-party signed packet-capture driver that the
// owner installs once (docs/networking.md). It is loaded at run time, so WSM builds and runs
// without it. Frame rules (Ethernet pass-through, Wi-Fi MAC translation) are in l2_macnat.hpp.
//
//   wsm-netbridge --adapter {GUID} --guest-mac 52:54:00:30:70:2d --listen 17432 --qemu 17431
//                 [--wifi] [--status FILE] [--parent PID] [--qemu-pid PID]
//   wsm-netbridge --check [--adapter {GUID}]        prints what is missing, exit 0 when ready
#include "wsm/l2_macnat.hpp"
#include "wsm/net_config.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

using namespace wsm::runtime;

namespace {

struct PcapPkthdr { long tv_sec, tv_usec; unsigned caplen, len; };       // struct timeval is 2 x long on Windows
struct Pcap;
struct Api {
    HMODULE dll = nullptr;
    Pcap* (*open_live)(const char*, int, int, int, char*) = nullptr;
    int (*next_ex)(Pcap*, PcapPkthdr**, const unsigned char**) = nullptr;
    int (*sendpacket)(Pcap*, const unsigned char*, int) = nullptr;
    int (*setdirection)(Pcap*, int) = nullptr;
    void (*close)(Pcap*) = nullptr;
    char* (*geterr)(Pcap*) = nullptr;
};

bool load_npcap(Api& a) {
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring dir = std::wstring(sys) + L"\\Npcap";
    if (GetFileAttributesW((dir + L"\\wpcap.dll").c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    SetDllDirectoryW(dir.c_str());
    a.dll = LoadLibraryW((dir + L"\\wpcap.dll").c_str());
    if (!a.dll) return false;
    auto sym = [&](const char* n) { return GetProcAddress(a.dll, n); };
    a.open_live = reinterpret_cast<decltype(a.open_live)>(sym("pcap_open_live"));
    a.next_ex = reinterpret_cast<decltype(a.next_ex)>(sym("pcap_next_ex"));
    a.sendpacket = reinterpret_cast<decltype(a.sendpacket)>(sym("pcap_sendpacket"));
    a.setdirection = reinterpret_cast<decltype(a.setdirection)>(sym("pcap_setdirection"));
    a.close = reinterpret_cast<decltype(a.close)>(sym("pcap_close"));
    a.geterr = reinterpret_cast<decltype(a.geterr)>(sym("pcap_geterr"));
    return a.open_live && a.next_ex && a.sendpacket && a.close;
}

bool parse_mac(const std::string& s, l2::Mac& m) {
    if (!net::valid_mac(s)) return false;
    for (int i = 0; i < 6; ++i) m[i] = static_cast<uint8_t>(std::strtol(s.substr(i * 3, 2).c_str(), nullptr, 16));
    return true;
}

// The PC adapter's MAC, by its GUID ("{...}").
bool adapter_mac(const std::string& guid, l2::Mac& mac) {
    ULONG size = 0;
    GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, nullptr, &size);
    std::string buf(size, '\0');
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, list, &size) != NO_ERROR) return false;
    for (auto* a = list; a; a = a->Next)
        if (a->AdapterName && net::lower(a->AdapterName) == net::lower(guid) && a->PhysicalAddressLength == 6) { std::copy(a->PhysicalAddress, a->PhysicalAddress + 6, mac.begin()); return true; }
    return false;
}

std::string arg_value(int argc, char** argv, const char* name) {
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == name) return argv[i + 1];
    return "";
}
bool has_flag(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == name) return true;
    return false;
}

} // namespace

int main(int argc, char** argv) {
    std::string guid = arg_value(argc, argv, "--adapter");
    if (!guid.empty() && guid.front() != '{') guid = "{" + guid + "}";
    Api api;
    const bool npcap = load_npcap(api);

    if (has_flag(argc, argv, "--check")) {
        l2::Mac m{};
        std::cout << "{\"npcap\":" << (npcap ? "true" : "false") << ",\"adapter\":" << (!guid.empty() && adapter_mac(guid, m) ? "true" : "false") << "}\n";
        return npcap ? 0 : 3;
    }
    if (!npcap) { std::cerr << "Npcap is not installed (no wpcap.dll in System32\\Npcap).\n"; return 3; }

    l2::Mac host{}, guest{};
    if (!parse_mac(arg_value(argc, argv, "--guest-mac"), guest)) { std::cerr << "--guest-mac is missing or invalid.\n"; return 2; }
    if (!adapter_mac(guid, host)) { std::cerr << "Adapter " << guid << " was not found.\n"; return 4; }
    const int listen_port = std::atoi(arg_value(argc, argv, "--listen").c_str());
    const int qemu_port = std::atoi(arg_value(argc, argv, "--qemu").c_str());
    if (listen_port < 1024 || qemu_port < 1024) { std::cerr << "--listen and --qemu need UDP ports.\n"; return 2; }
    const bool wifi = has_flag(argc, argv, "--wifi");
    const std::string status_file = arg_value(argc, argv, "--status");
    const DWORD parent = static_cast<DWORD>(std::atoi(arg_value(argc, argv, "--parent").c_str()));

    char err[256]{};
    // Ethernet: promiscuous, because the Mac's own MAC must be received. Wi-Fi: only frames for this PC's MAC.
    Pcap* cap = api.open_live(("\\Device\\NPF_" + guid).c_str(), 65535, wifi ? 0 : 1, 20, err);
    if (!cap) { std::cerr << "Could not open the adapter: " << err << "\n"; return 5; }
    if (api.setdirection) api.setdirection(cap, 1 /*PCAP_D_IN: never see our own injected frames*/);

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{}, qemu{};
    me.sin_family = qemu.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &me.sin_addr);
    qemu.sin_addr = me.sin_addr;
    me.sin_port = htons(static_cast<u_short>(listen_port));
    qemu.sin_port = htons(static_cast<u_short>(qemu_port));
    if (bind(sock, reinterpret_cast<sockaddr*>(&me), sizeof(me)) != 0) { std::cerr << "UDP port " << listen_port << " is in use.\n"; return 6; }
    DWORD tmo = 200;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tmo), sizeof(tmo));
    // A reset from an absent QEMU must not end the loop (Windows reports ICMP port-unreachable on UDP).
    DWORD off = 0, bytes = 0;
    WSAIoctl(sock, _WSAIOW(IOC_VENDOR, 12) /*SIO_UDP_CONNRESET*/, &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);

    l2::Bridge bridge(host, guest, wifi);
    std::mutex mu;
    std::atomic<bool> run{true};

    std::thread to_wire([&] {
        std::string buf(65536, '\0');
        while (run) {
            const int n = recv(sock, buf.data(), static_cast<int>(buf.size()), 0);
            if (n < 14) continue;
            l2::Frame f(buf.begin(), buf.begin() + n);
            bool send;
            { std::lock_guard<std::mutex> l(mu); send = bridge.to_wire(f); }
            if (send) api.sendpacket(cap, f.data(), static_cast<int>(f.size()));
        }
    });
    std::thread to_guest([&] {
        while (run) {
            PcapPkthdr* h = nullptr; const unsigned char* data = nullptr;
            const int r = api.next_ex(cap, &h, &data);
            if (r < 0) { run = false; break; }                       // adapter went away
            if (r == 0 || !h || h->caplen < 14) continue;
            l2::Frame f(data, data + h->caplen);
            bool send;
            { std::lock_guard<std::mutex> l(mu); send = bridge.to_guest(f); }
            if (send) sendto(sock, reinterpret_cast<const char*>(f.data()), static_cast<int>(f.size()), 0, reinterpret_cast<sockaddr*>(&qemu), sizeof(qemu));
        }
    });

    HANDLE parent_h = parent ? OpenProcess(SYNCHRONIZE, FALSE, parent) : nullptr;
    const DWORD qpid = static_cast<DWORD>(std::atoi(arg_value(argc, argv, "--qemu-pid").c_str()));
    HANDLE qemu_h = qpid ? OpenProcess(SYNCHRONIZE, FALSE, qpid) : nullptr;   // the Mac's QEMU: leave when it does
    int tick = 0;
    while (run) {
        Sleep(500);
        if (parent_h && WaitForSingleObject(parent_h, 0) == WAIT_OBJECT_0) run = false;
        if (qemu_h && WaitForSingleObject(qemu_h, 0) == WAIT_OBJECT_0) run = false;
        if (!status_file.empty() && ++tick % 2 == 0) {
            std::lock_guard<std::mutex> l(mu);
            const auto s = bridge.stats();
            const uint32_t ip = bridge.guest_ip();
            char ipbuf[32] = "";
            if (ip) std::snprintf(ipbuf, sizeof ipbuf, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
            std::ofstream(status_file, std::ios::trunc) << "{\"running\":true,\"guest_ip\":\"" << ipbuf << "\",\"mode\":\"" << (wifi ? "macnat" : "transparent")
                << "\",\"to_wire\":" << s.to_wire << ",\"to_guest\":" << s.to_guest << ",\"dropped_wire\":" << s.dropped_wire
                << ",\"dropped_guest\":" << s.dropped_guest << ",\"tick\":" << GetTickCount64() << "}";
        }
    }
    run = false;
    closesocket(sock);
    to_wire.join();
    to_guest.join();
    api.close(cap);
    if (!status_file.empty()) std::ofstream(status_file, std::ios::trunc) << "{\"running\":false}";
    return 0;
}
