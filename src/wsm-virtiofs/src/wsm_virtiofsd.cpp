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
#include <chrono>
#include <map>
#include <algorithm>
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

// Request statistics, printed every few seconds while busy: what the guest's client really sends.
struct Stats {
    std::map<uint32_t, uint64_t> ops, bytes; std::map<uint32_t, double> secs;
    std::map<uint32_t, uint64_t> read_sizes; uint64_t backlog_sum = 0, backlog_n = 0, backlog_max = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    bool any = false;
    void flush() {
        if (!any) return;
        for (auto& kv : ops) std::fprintf(stderr, "op %u: %llu reqs, %.1f MB, %.2f ms avg server time\n", kv.first, static_cast<unsigned long long>(kv.second), bytes[kv.first] / 1048576.0, secs[kv.first] / kv.second * 1000);
        for (auto& kv : read_sizes) std::fprintf(stderr, "  read/write size %u: %llu\n", kv.first, static_cast<unsigned long long>(kv.second));
        std::fprintf(stderr, "  socket backlog avg %.2f max %llu\n", backlog_n ? double(backlog_sum) / backlog_n : 0.0, static_cast<unsigned long long>(backlog_max));
        ops.clear(); bytes.clear(); secs.clear(); read_sizes.clear(); backlog_sum = backlog_n = backlog_max = 0; any = false;
    }
};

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
        std::vector<uint8_t> buf; Stats st;
        for (;;) {
            uint32_t hdr[2];
            if (!read_all(c, hdr, sizeof hdr) || hdr[0] < 4 || hdr[0] > (8u << 20)) break;
            buf.resize(hdr[0] - 4);
            if (!read_all(c, buf.data(), buf.size())) break;
            u_long pending = 0; ioctlsocket(c, FIONREAD, &pending);
            const uint32_t opcode = buf.size() >= 8 ? *reinterpret_cast<uint32_t*>(buf.data() + 4) : 0;
            auto t0 = std::chrono::steady_clock::now();
            auto reply = server.handle(buf.data(), buf.size());
            const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            st.any = true; st.ops[opcode]++; st.secs[opcode] += dt;
            st.backlog_sum += pending; st.backlog_n++; st.backlog_max = std::max<uint64_t>(st.backlog_max, pending);
            if ((opcode == 15 || opcode == 16) && buf.size() >= 56) { uint32_t sz = *reinterpret_cast<uint32_t*>(buf.data() + 40 + 16); st.read_sizes[sz]++; st.bytes[opcode] += sz; }
            if (opcode == 26 && buf.size() >= 56) std::fprintf(stderr, "INIT from client: minor %u max_readahead %u flags 0x%x\n", *reinterpret_cast<uint32_t*>(buf.data() + 44), *reinterpret_cast<uint32_t*>(buf.data() + 48), *reinterpret_cast<uint32_t*>(buf.data() + 52));
            if (std::chrono::steady_clock::now() - st.last > std::chrono::seconds(5)) { st.flush(); st.last = std::chrono::steady_clock::now(); }
            if (reply.empty()) continue;   // FORGET etc.: no reply
            uint32_t rh[2] = {static_cast<uint32_t>(reply.size() + 4), hdr[1]};
            if (!write_all(c, rh, sizeof rh) || !write_all(c, reply.data(), reply.size())) break;
        }
        closesocket(c);
    }
}
