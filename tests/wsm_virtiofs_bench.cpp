// Host-only micro benchmark of FuseServer: per-operation cost on this Windows machine (no VM).  usage: wsm_virtiofs_bench <folder with d00..d49/f*>
#include "wsm/fuse_abi.hpp"
#include "wsm/fuse_server.hpp"
#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using namespace wsm::virtiofs; using namespace wsm::virtiofs::fuse;
static uint64_t g_u = 1;
static std::vector<uint8_t> req(uint32_t op, uint64_t node, const void* a = nullptr, size_t an = 0, const std::string& name = {}) {
    std::vector<uint8_t> r(sizeof(InHeader) + an + (name.empty() ? 0 : name.size() + 1));
    InHeader h{}; h.len = (uint32_t)r.size(); h.opcode = op; h.unique = g_u++; h.nodeid = node; h.uid = 501; h.gid = 20;
    memcpy(r.data(), &h, sizeof h); if (an) memcpy(r.data() + sizeof h, a, an);
    if (!name.empty()) memcpy(r.data() + sizeof h + an, name.c_str(), name.size() + 1);
    return r;
}
template <class T> static T body(const std::vector<uint8_t>& r, size_t off = 0) { T t{}; memcpy(&t, r.data() + 16 + off, sizeof t); return t; }
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    int w = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0); std::wstring root(w - 1, L'\0'); MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, root.data(), w);
    ServerOptions o; o.root = root; FuseServer s(o);
    InitIn ii{7, 36, 1 << 20, INIT_DO_READDIRPLUS}; s.handle(req(INIT, 0, &ii, sizeof ii).data(), sizeof(InHeader) + sizeof ii);
    const int N = 2000; std::vector<uint64_t> dirs(50);
    double t = now();
    for (int d = 0; d < 50; d++) { char n[8]; snprintf(n, sizeof n, "d%02d", d); auto r = req(LOOKUP, 1, nullptr, 0, n); auto rr = s.handle(r.data(), r.size()); dirs[d] = body<EntryOut>(rr).nodeid; }
    printf("LOOKUP dir (50): %.1f us each\n", (now() - t) / 50 * 1e6);
    std::vector<uint64_t> files(N); t = now();
    for (int i = 0; i < N; i++) { char n[16]; snprintf(n, sizeof n, "f%d", i); auto r = req(LOOKUP, dirs[i % 50], nullptr, 0, n); auto rr = s.handle(r.data(), r.size()); files[i] = body<EntryOut>(rr).nodeid; }
    printf("LOOKUP file (cold, %d): %.1f us each\n", N, (now() - t) / N * 1e6);
    t = now();
    for (int i = 0; i < N; i++) { char n[16]; snprintf(n, sizeof n, "f%d", i); auto r = req(LOOKUP, dirs[i % 50], nullptr, 0, n); s.handle(r.data(), r.size()); }
    printf("LOOKUP file (again, %d): %.1f us each\n", N, (now() - t) / N * 1e6);
    GetattrIn ga{}; t = now();
    for (int i = 0; i < N; i++) { auto r = req(GETATTR, files[i], &ga, sizeof ga); s.handle(r.data(), r.size()); }
    printf("GETATTR: %.1f us each\n", (now() - t) / N * 1e6);
    OpenIn oi{0, 0}; t = now(); double to = 0, tr = 0, tc = 0;
    for (int i = 0; i < 500; i++) {
        double a = now(); auto r = req(OPEN, files[i], &oi, sizeof oi); auto rr = s.handle(r.data(), r.size()); uint64_t fh = body<OpenOut>(rr).fh; double b = now();
        ReadIn ri{fh, 0, 4096, 0, 0, 0, 0}; auto q = req(READ, files[i], &ri, sizeof ri); s.handle(q.data(), q.size()); double c = now();
        ReleaseIn rl{fh, 0, 0, 0}; auto z = req(RELEASE, files[i], &rl, sizeof rl); s.handle(z.data(), z.size()); double d = now();
        to += b - a; tr += c - b; tc += d - c;
    }
    printf("OPEN: %.1f us  READ 4K: %.1f us  RELEASE: %.1f us\n", to / 500 * 1e6, tr / 500 * 1e6, tc / 500 * 1e6);
    t = now();
    for (int d = 0; d < 50; d++) {
        auto r = req(OPENDIR, dirs[d], &oi, sizeof oi); auto rr = s.handle(r.data(), r.size()); uint64_t fh = body<OpenOut>(rr).fh;
        ReadIn ri{fh, 0, 1 << 20, 0, 0, 0, 0}; auto q = req(READDIRPLUS, dirs[d], &ri, sizeof ri); s.handle(q.data(), q.size());
        auto z = req(RELEASEDIR, dirs[d], &fh, sizeof fh); s.handle(z.data(), z.size());
    }
    printf("OPENDIR+READDIRPLUS(60 entries)+RELEASEDIR: %.1f us per dir\n", (now() - t) / 50 * 1e6);
    ReadIn rb{0, 0, 1 << 20, 0, 0, 0, 0}; { auto r = req(LOOKUP, 1, nullptr, 0, "big.bin"); auto rr = s.handle(r.data(), r.size()); uint64_t bn = body<EntryOut>(rr).nodeid;
      auto o2 = req(OPEN, bn, &oi, sizeof oi); auto o3 = s.handle(o2.data(), o2.size()); rb.fh = body<OpenOut>(o3).fh; t = now();
      for (int i = 0; i < 100; i++) { rb.offset = (uint64_t)(i % 100) << 20; auto q = req(READ, bn, &rb, sizeof rb); s.handle(q.data(), q.size()); }
      printf("READ 1 MiB: %.0f us (%.0f MB/s)\n", (now() - t) / 100 * 1e6, 100.0 / (now() - t)); }
    return 0;
}
