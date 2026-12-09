// wsmfuse.dll: the FUSE server as a C API, loaded by QEMU's virtio-fs-wsm device so a request is a
// function call (no socket, no thread hop). Design F, docs/native-storage.md.
#include "wsm/fuse_server.hpp"
#include <windows.h>
#include <cstring>
#include <string>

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

__declspec(dllexport) void wsmfuse_close(void* h) { delete static_cast<wsm::virtiofs::FuseServer*>(h); }

}
