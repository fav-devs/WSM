// wsmfuse.dll: the FUSE server as a C API, loaded by QEMU's virtio-fs-wsm device so a request is a
// function call (no socket, no thread hop). Design F, docs/native-storage.md.
#include "wsm/fuse_server.hpp"
#include <windows.h>
#include <cstring>
#include <string>
#include <vector>

extern "C" {

__declspec(dllexport) void* wsmfuse_open(const wchar_t* root, int read_only, double attr_timeout_s) {
    try {
        wsm::virtiofs::ServerOptions o;
        o.root = root; o.read_only = read_only != 0; o.attr_timeout_s = attr_timeout_s > 0 ? attr_timeout_s : 1.0;
        return new wsm::virtiofs::FuseServer(std::move(o));
    } catch (...) { return nullptr; }
}

// Returns the reply length written to out (0: no reply, e.g. FORGET), or (size_t)-1 when out is too small.
__declspec(dllexport) size_t wsmfuse_handle(void* h, const uint8_t* req, size_t len, uint8_t* out, size_t cap) {
    try {
        auto r = static_cast<wsm::virtiofs::FuseServer*>(h)->handle(req, len);
        if (r.size() > cap) return static_cast<size_t>(-1);
        if (!r.empty()) std::memcpy(out, r.data(), r.size());
        return r.size();
    } catch (...) { return static_cast<size_t>(-1); }
}

// Packs up to `max` pending invalidations as 128-byte records {u32 kind, u32 name_len, u64 nodeid, u8 name[96], u8 pad[16]} into out (wsm_fs_proto.h
// struct wsmfs_notify). Returns the record count; when entries were dropped, the first record is kind ALL.
__declspec(dllexport) int wsmfuse_poll_inval(void* h, uint8_t* out, int max) {
    try {
        std::vector<wsm::virtiofs::Invalidation> v; bool overflow = false;
        static_cast<wsm::virtiofs::FuseServer*>(h)->drain_invalidations(v, static_cast<size_t>(max), overflow);
        int n = 0;
        auto put = [&](uint32_t kind, uint64_t node, const std::string& name) {
            uint8_t* r = out + static_cast<size_t>(n) * 128; std::memset(r, 0, 128);
            uint32_t len = static_cast<uint32_t>(name.size() > 96 ? 96 : name.size());
            std::memcpy(r, &kind, 4); std::memcpy(r + 4, &len, 4); std::memcpy(r + 8, &node, 8); if (len) std::memcpy(r + 16, name.data(), len); n++;
        };
        if (overflow && max > 0) put(3, 0, "");
        for (auto& i : v) { if (n >= max) break; if (i.kind == wsm::virtiofs::Invalidation::Entry && i.name.size() > 96) put(3, 0, ""); else put(i.kind, i.nodeid, i.name); }
        return n;
    } catch (...) { return 0; }
}

__declspec(dllexport) void wsmfuse_close(void* h) { delete static_cast<wsm::virtiofs::FuseServer*>(h); }

}
