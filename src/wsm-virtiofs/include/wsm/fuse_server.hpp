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

// A change made on Windows (not through this server) that the guest's caches must hear about.
struct Invalidation {
    enum Kind : uint32_t { Inode = 1, Entry = 2, All = 3 };
    uint32_t kind = All;
    uint64_t nodeid = 0;     // Inode: the node; Entry: the parent directory
    std::string name;        // Entry: UTF-8 name inside that directory
};

class FuseServer {
public:
    explicit FuseServer(ServerOptions opts);
    ~FuseServer();
    FuseServer(const FuseServer&) = delete;
    FuseServer& operator=(const FuseServer&) = delete;

    // Thread-safe (one lock); the prototype serves requests one at a time.
    std::vector<uint8_t> handle(const uint8_t* request, size_t length);

    // Moves pending invalidations into `out` (at most `max`); `overflow` is set if some were dropped (the guest must then drop everything).
    void drain_invalidations(std::vector<Invalidation>& out, size_t max, bool& overflow);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wsm::virtiofs
