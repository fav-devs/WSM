// wsm-virtiofsd: serves one Windows folder to the Mac over a QEMU chardev (design F).
// QEMU's virtio-fs-wsm device connects to 127.0.0.1:PORT; each frame is
//   u32 length (of the rest) | u32 tag | FUSE request bytes     (QEMU -> here)
//   u32 length (of the rest) | u32 tag | FUSE reply bytes       (here -> QEMU)
// The tag lets the device complete the right virtqueue element. Requests are served in order.
// Usage: wsm-virtiofsd <folder> [--port 17423] [--read-only]
#include "wsm/fuse_server.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static bool read_all(SOCKET s, void* p, size_t n) {
    char* c = static_cast<char*>(p);
    while (n) { int k = recv(s, c, static_cast<int>(n), 0); if (k <= 0) return false; c += k; n -= static_cast<size_t>(k); }
    return true;
}
static bool write_all(SOCKET s, const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n) { int k = send(s, c, static_cast<int>(n), 0); if (k <= 0) return false; c += k; n -= static_cast<size_t>(k); }
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: wsm-virtiofsd <folder> [--port N] [--read-only]\n"); return 2; }
    int port = 17423; wsm::virtiofs::ServerOptions o; bool ro = false;
    int wn = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
    o.root.resize(static_cast<size_t>(wn)); MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, o.root.data(), wn); o.root.resize(static_cast<size_t>(wn) - 1);
    for (int i = 2; i < argc; ++i) { if (!std::strcmp(argv[i], "--port") && i + 1 < argc) port = std::atoi(argv[++i]); else if (!std::strcmp(argv[i], "--read-only")) ro = true; }
    o.read_only = ro;
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&yes), sizeof yes);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(port)); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);   // loopback only
    if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls, 1) != 0) { std::fprintf(stderr, "cannot listen on 127.0.0.1:%d\n", port); return 1; }
    wsm::virtiofs::FuseServer server(o);
    std::fprintf(stderr, "serving %s on 127.0.0.1:%d%s\n", argv[1], port, ro ? " (read-only)" : "");
    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        int nodelay = 1; setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&nodelay), sizeof nodelay);
        std::vector<uint8_t> buf;
        for (;;) {
            uint32_t hdr[2];
            if (!read_all(c, hdr, sizeof hdr) || hdr[0] < 4 || hdr[0] > (8u << 20)) break;
            buf.resize(hdr[0] - 4);
            if (!read_all(c, buf.data(), buf.size())) break;
            auto reply = server.handle(buf.data(), buf.size());
            if (reply.empty()) continue;   // FORGET etc.: no reply
            uint32_t rh[2] = {static_cast<uint32_t>(reply.size() + 4), hdr[1]};
            if (!write_all(c, rh, sizeof rh) || !write_all(c, reply.data(), reply.size())) break;
        }
        closesocket(c);
    }
}
