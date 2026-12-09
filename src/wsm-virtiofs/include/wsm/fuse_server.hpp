#pragma once
// FUSE server that exposes one Windows folder to a virtio-fs client (the Mac's AppleVirtIOFS).
// Transport-free: handle() takes one FUSE request (header + arguments, as the guest wrote it) and
// returns the reply (header + payload), or an empty vector for requests with no reply (FORGET).
// Experimental (docs/native-storage.md, design F); not wired into anything by default.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace wsm::virtiofs {

struct ServerOptions {
    std::wstring root;               // Windows folder to export
    bool read_only = false;
    double attr_timeout_s = 1.0;     // how long the guest may cache attributes / names (coherence with Windows edits)
};

class FuseServer {
public:
    explicit FuseServer(ServerOptions opts);
    ~FuseServer();
    FuseServer(const FuseServer&) = delete;
    FuseServer& operator=(const FuseServer&) = delete;

    // Thread-safe (one lock); the prototype serves requests one at a time.
    std::vector<uint8_t> handle(const uint8_t* request, size_t length);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wsm::virtiofs
