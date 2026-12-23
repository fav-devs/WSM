// Real sockets on this PC: who is listening on a port, as WSM's launchers ask it (#258).
#include "wsm/service_port.hpp"

#include <ws2tcpip.h>

#include <cstdio>
#include <filesystem>

#pragma comment(lib, "ws2_32.lib")

using namespace wsm::runtime;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

static SOCKET listen_on(u_long address, unsigned short& port, bool exclusive) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int on = 1;
    if (exclusive) setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(address);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(s, 4) != 0) { closesocket(s); return INVALID_SOCKET; }
    int len = sizeof(a);
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    port = ntohs(a.sin_port);
    return s;
}

int main() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const std::wstring self = std::filesystem::path(path).filename().wstring();
    CHECK(_wcsicmp(process_file_name(GetCurrentProcessId()).c_str(), self.c_str()) == 0);

    // Another program on every address: it accepts connections to 127.0.0.1, but it isn't wsmd.
    unsigned short port = 0;
    SOCKET other = listen_on(INADDR_ANY, port, false);
    CHECK(other != INVALID_SOCKET);
    CHECK(!service_listening(port, L"wsmd.exe"));
    CHECK(service_listening(port, self.c_str()));
    const std::wstring message = port_conflict_message(port, L"wsmd.exe");
    CHECK(message.find(self) != std::wstring::npos);
    CHECK(message.find(std::to_wstring(port)) != std::wstring::npos);
    CHECK(port_conflict_message(port, self.c_str()).empty());

    // wsmd binds as it does in wsmd.cpp, beside it, and gets the connections.
    SOCKET service = listen_on(INADDR_LOOPBACK, port, true);
    CHECK(service != INVALID_SOCKET);
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(client, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0);
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(service, &ready);
    timeval wait{2, 0};
    CHECK(select(0, &ready, nullptr, nullptr, &wait) == 1);
    closesocket(client);
    closesocket(service);
    closesocket(other);

    // Nobody there.
    CHECK(!service_listening(port, self.c_str()));
    CHECK(port_conflict_message(port, L"wsmd.exe").empty());
    WSACleanup();
    if (!failures) std::printf("service port tests passed\n");
    return failures ? 1 : 0;
}
