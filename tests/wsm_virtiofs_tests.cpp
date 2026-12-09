#include "wsm/fuse_abi.hpp"
#include "wsm/fuse_server.hpp"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
using namespace wsm::virtiofs;
using namespace wsm::virtiofs::fuse;
namespace fs = std::filesystem;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static uint64_t g_unique = 1;
static std::vector<uint8_t> req(uint32_t op, uint64_t node, const void* a = nullptr, size_t an = 0, const std::string& name = {}, const std::string& name2 = {}) {
    std::vector<uint8_t> r(sizeof(InHeader) + an + (name.empty() ? 0 : name.size() + 1) + (name2.empty() ? 0 : name2.size() + 1));
    InHeader h{}; h.len = static_cast<uint32_t>(r.size()); h.opcode = op; h.unique = g_unique++; h.nodeid = node; h.uid = 501; h.gid = 20;
    std::memcpy(r.data(), &h, sizeof h);
    if (an) std::memcpy(r.data() + sizeof h, a, an);
    size_t at = sizeof h + an;
    if (!name.empty()) { std::memcpy(r.data() + at, name.c_str(), name.size() + 1); at += name.size() + 1; }
    if (!name2.empty()) std::memcpy(r.data() + at, name2.c_str(), name2.size() + 1);
    return r;
}
static int err_of(const std::vector<uint8_t>& r) { OutHeader h; std::memcpy(&h, r.data(), sizeof h); return h.error; }
template <class T> static T body(const std::vector<uint8_t>& r, size_t off = 0) { T t{}; std::memcpy(&t, r.data() + sizeof(OutHeader) + off, sizeof t); return t; }
static std::vector<uint8_t> send(FuseServer& s, const std::vector<uint8_t>& r) { return s.handle(r.data(), r.size()); }

int main() {
    fs::path root = fs::temp_directory_path() / ("wsm-virtiofs-test-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(root); fs::create_directories(root / "sub");
    { std::ofstream(root / "hello.txt", std::ios::binary) << "hello world"; }
    ServerOptions o; o.root = root.wstring();
    FuseServer s(o);

    InitIn ii{7, 36, 131072, INIT_ASYNC_READ | INIT_DO_READDIRPLUS | (1u << 20)};
    auto r = send(s, req(INIT, 0, &ii, sizeof ii));
    CHECK(err_of(r) == 0); auto io = body<InitOut>(r);
    CHECK(io.major == 7 && io.minor == 31 && (io.flags & INIT_DO_READDIRPLUS) && !(io.flags & (1u << 20)));

    r = send(s, req(LOOKUP, 1, nullptr, 0, "hello.txt")); CHECK(err_of(r) == 0);
    auto e = body<EntryOut>(r); CHECK(e.attr.size == 11 && (e.attr.mode & 0170000) == S_IFREG_ && e.attr.uid == 501);
    uint64_t hello = e.nodeid;
    CHECK(err_of(send(s, req(LOOKUP, 1, nullptr, 0, "missing"))) == -E_NOENT);
    CHECK(err_of(send(s, req(LOOKUP, 1, nullptr, 0, "..\\x"))) == -E_NOENT);

    OpenIn oi{0, 0}; r = send(s, req(OPEN, hello, &oi, sizeof oi)); CHECK(err_of(r) == 0);
    uint64_t fh = body<OpenOut>(r).fh;
    ReadIn ri{fh, 6, 100, 0, 0, 0, 0}; r = send(s, req(READ, hello, &ri, sizeof ri));
    CHECK(err_of(r) == 0 && r.size() == sizeof(OutHeader) + 5 && std::memcmp(r.data() + 16, "world", 5) == 0);
    ri.offset = 500; r = send(s, req(READ, hello, &ri, sizeof ri)); CHECK(err_of(r) == 0 && r.size() == sizeof(OutHeader));   // EOF
    ReleaseIn rel{fh, 0, 0, 0}; CHECK(err_of(send(s, req(RELEASE, hello, &rel, sizeof rel))) == 0);
    CHECK(err_of(send(s, req(READ, hello, &ri, sizeof ri))) == -E_BADF);

    // create, write, read back, truncate, rename, unlink
    CreateIn ci{2, 0644, 0, 0}; r = send(s, req(CREATE, 1, &ci, sizeof ci, "new.bin")); CHECK(err_of(r) == 0);
    auto ce = body<EntryOut>(r); auto co = body<OpenOut>(r, sizeof(EntryOut));
    std::string payload(70000, 'x'); payload[69999] = 'Z';
    std::vector<uint8_t> wbuf(sizeof(WriteIn) + payload.size()); WriteIn wi{co.fh, 0, static_cast<uint32_t>(payload.size()), 0, 0, 0, 0};
    std::memcpy(wbuf.data(), &wi, sizeof wi); std::memcpy(wbuf.data() + sizeof wi, payload.data(), payload.size());
    r = send(s, req(WRITE, ce.nodeid, wbuf.data(), wbuf.size())); CHECK(err_of(r) == 0 && body<WriteOut>(r).size == 70000);
    CHECK(fs::file_size(root / "new.bin") == 70000);
    ReadIn rj{co.fh, 69999, 10, 0, 0, 0, 0}; r = send(s, req(READ, ce.nodeid, &rj, sizeof rj)); CHECK(r.size() == sizeof(OutHeader) + 1 && r[16] == 'Z');
    SetattrIn sa{}; sa.valid = FATTR_SIZE; sa.size = 10; r = send(s, req(SETATTR, ce.nodeid, &sa, sizeof sa));
    CHECK(err_of(r) == 0 && body<AttrOut>(r).attr.size == 10);
    ReleaseIn rel2{co.fh, 0, 0, 0}; send(s, req(RELEASE, ce.nodeid, &rel2, sizeof rel2));
    CHECK(err_of(send(s, req(CREATE, 1, &ci, sizeof ci, "new.bin"))) == -E_EXIST);

    MkdirIn mk{0755, 0}; r = send(s, req(MKDIR, 1, &mk, sizeof mk, "d")); CHECK(err_of(r) == 0 && (body<EntryOut>(r).attr.mode & 0170000) == S_IFDIR_);
    RenameIn rn{body<EntryOut>(r).nodeid}; CHECK(err_of(send(s, req(RENAME, 1, &rn, sizeof rn, "new.bin", "moved.bin"))) == 0);
    CHECK(fs::exists(root / "d" / "moved.bin") && !fs::exists(root / "new.bin"));
    CHECK(err_of(send(s, req(RMDIR, 1, nullptr, 0, "d"))) == -E_NOTEMPTY);
    uint64_t dnode = rn.newdir;
    CHECK(err_of(send(s, req(UNLINK, dnode, nullptr, 0, "moved.bin"))) == 0);
    CHECK(err_of(send(s, req(RMDIR, 1, nullptr, 0, "d"))) == 0);

    // directory listing, plain and plus, with offsets
    r = send(s, req(OPENDIR, 1, &oi, sizeof oi)); CHECK(err_of(r) == 0); uint64_t dh = body<OpenOut>(r).fh;
    ReadIn rd{dh, 0, 4096, 0, 0, 0, 0}; r = send(s, req(READDIR, 1, &rd, sizeof rd)); CHECK(err_of(r) == 0);
    int names = 0; for (size_t at = 16; at + sizeof(Dirent) <= r.size();) { Dirent d; std::memcpy(&d, r.data() + at, sizeof d); names++; at += (sizeof d + d.namelen + 7) & ~size_t(7); }
    CHECK(names == 4);   // ., .., hello.txt, sub
    rd.offset = 3; r = send(s, req(READDIR, 1, &rd, sizeof rd)); CHECK(r.size() > 16 && r.size() < 100);   // just "sub"
    r = send(s, req(READDIRPLUS, 1, &rd, sizeof(rd))); CHECK(err_of(r) == 0);
    rd.offset = 0; r = send(s, req(READDIRPLUS, 1, &rd, sizeof rd)); CHECK(err_of(r) == 0);
    EntryOut pe; std::memcpy(&pe, r.data() + 16, sizeof pe); CHECK(pe.nodeid > 1 && pe.attr.mode != 0);
    CHECK(err_of(send(s, req(RELEASEDIR, 1, &dh, sizeof dh))) == 0);

    r = send(s, req(STATFS, 1)); CHECK(err_of(r) == 0 && body<Kstatfs>(r).blocks > 0);
    CHECK(err_of(send(s, req(SYMLINK, 1, nullptr, 0, "a", "b"))) == -E_NOSYS);
    ForgetIn fo{2};   // looked up twice: LOOKUP and READDIRPLUS
    CHECK(send(s, req(FORGET, hello, &fo, sizeof fo)).empty());
    CHECK(err_of(send(s, req(GETATTR, hello))) == -E_NOENT);   // forgotten node

    FuseServer ro(ServerOptions{root.wstring(), true, 1.0});
    ro.handle(req(INIT, 0, &ii, sizeof ii).data(), sizeof(InHeader) + sizeof ii);
    CHECK(err_of(send(ro, req(MKDIR, 1, &mk, sizeof mk, "x"))) == -E_ROFS);

    fs::remove_all(root);
    std::puts("virtiofs tests passed");
    return 0;
}
