#include "wsm/fuse_abi.hpp"
#include "wsm/fuse_server.hpp"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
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
    CHECK(err_of(send(s, req(LINK, 1, nullptr, 0, "a", "b"))) == -E_NOSYS);
    ForgetIn fo{2};   // looked up twice: LOOKUP and READDIRPLUS
    CHECK(send(s, req(FORGET, hello, &fo, sizeof fo)).empty());
    CHECK(err_of(send(s, req(GETATTR, hello))) == -E_NOENT);   // forgotten node


    // size seen by a directory listing right after a write through an open handle (NTFS directory entries lag behind open handles)
    {
        CreateIn c2{2, 0644, 0, 0}; auto rc = send(s, req(CREATE, 1, &c2, sizeof c2, "sz.bin")); CHECK(err_of(rc) == 0);
        auto ce2 = body<EntryOut>(rc); auto co2 = body<OpenOut>(rc, sizeof(EntryOut));
        std::string ten = "0123456789"; std::vector<uint8_t> wb(sizeof(WriteIn) + ten.size()); WriteIn w2{co2.fh, 0, 10, 0, 0, 0, 0};
        std::memcpy(wb.data(), &w2, sizeof w2); std::memcpy(wb.data() + sizeof w2, ten.data(), 10);
        CHECK(err_of(send(s, req(WRITE, ce2.nodeid, wb.data(), wb.size()))) == 0);
        auto od = send(s, req(OPENDIR, 1, &oi, sizeof oi)); uint64_t dh2 = body<OpenOut>(od).fh;
        ReadIn rd2{dh2, 0, 1 << 16, 0, 0, 0, 0}; auto pr = send(s, req(READDIRPLUS, 1, &rd2, sizeof rd2)); CHECK(err_of(pr) == 0);
        bool found = false;
        for (size_t at = 16; at + sizeof(EntryOut) + sizeof(Dirent) <= pr.size();) {
            EntryOut e; Dirent d; std::memcpy(&e, pr.data() + at, sizeof e); std::memcpy(&d, pr.data() + at + sizeof e, sizeof d);
            std::string nm(reinterpret_cast<const char*>(pr.data() + at + sizeof e + sizeof d), d.namelen);
            if (nm == "sz.bin") { found = true; CHECK(e.attr.size == 10); }
            at += sizeof e + ((sizeof d + d.namelen + 7) & ~size_t(7));
        }
        CHECK(found);
        auto ga2 = send(s, req(GETATTR, ce2.nodeid, nullptr, 0)); (void)ga2;
        ReleaseIn rl3{co2.fh, 0, 0, 0}; send(s, req(RELEASE, ce2.nodeid, &rl3, sizeof rl3));
        send(s, req(RELEASEDIR, 1, &dh2, sizeof dh2));
    }
    // symlinks: SYMLINK, READLINK, attributes, listing type
    {
        std::string args = std::string("lnk\0../target/file\0", 19); std::vector<uint8_t> sr(sizeof(InHeader) + args.size());
        InHeader h{}; h.len = (uint32_t)sr.size(); h.opcode = SYMLINK; h.unique = g_unique++; h.nodeid = 1; h.uid = 501; h.gid = 20;
        std::memcpy(sr.data(), &h, sizeof h); std::memcpy(sr.data() + sizeof h, args.data(), args.size());
        auto rs = send(s, sr); CHECK(err_of(rs) == 0);
        auto le = body<EntryOut>(rs); CHECK((le.attr.mode & 0170000) == 0120000 && le.attr.size == 14);
        auto rr = send(s, req(READLINK, le.nodeid)); CHECK(err_of(rr) == 0 && rr.size() == sizeof(OutHeader) + 14 && std::memcmp(rr.data() + 16, "../target/file", 14) == 0);
        auto lk = send(s, req(LOOKUP, 1, nullptr, 0, "lnk")); CHECK(err_of(lk) == 0 && (body<EntryOut>(lk).attr.mode & 0170000) == 0120000);
        CHECK(err_of(send(s, req(READLINK, 1))) != 0);   // a directory is not a link
        CHECK(err_of(send(s, req(UNLINK, 1, nullptr, 0, "lnk"))) == 0);
    }

    // execute bits survive (side table) and rename replaces a target that is open
    {
        CreateIn cx{2, 0755, 022, 0}; auto rx = send(s, req(CREATE, 1, &cx, sizeof cx, "tool.sh")); CHECK(err_of(rx) == 0);
        auto ex = body<EntryOut>(rx); CHECK((ex.attr.mode & 0777) == 0755);
        SetattrIn sm{}; sm.valid = FATTR_MODE; sm.mode = 0600; auto ra = send(s, req(SETATTR, ex.nodeid, &sm, sizeof sm)); CHECK(err_of(ra) == 0 && (body<AttrOut>(ra).attr.mode & 0777) == 0600);
        { std::ofstream(root / "x.lock", std::ios::binary) << "new"; std::ofstream(root / "x.cfg", std::ios::binary) << "old"; }
        auto lx = send(s, req(LOOKUP, 1, nullptr, 0, "x.cfg")); uint64_t xn = body<EntryOut>(lx).nodeid;
        OpenIn orr{0, 0}; auto ox = send(s, req(OPEN, xn, &orr, sizeof orr)); CHECK(err_of(ox) == 0);      // target stays open
        auto lk2 = send(s, req(LOOKUP, 1, nullptr, 0, "x.lock")); (void)lk2;
        RenameIn rnx{1}; CHECK(err_of(send(s, req(RENAME, 1, &rnx, sizeof rnx, "x.lock", "x.cfg"))) == 0);
        std::ifstream chk(root / "x.cfg", std::ios::binary); std::string got((std::istreambuf_iterator<char>(chk)), {}); CHECK(got == "new");
        ReleaseIn rlx{body<OpenOut>(ox).fh, 0, 0, 0}; send(s, req(RELEASE, xn, &rlx, sizeof rlx));
    }

    // drives mode: the root lists drive letters, system folders are read-only, a normal folder is writable
    {
        ServerOptions od; od.root = L"*:C"; FuseServer ds(od);
        ds.handle(req(INIT, 0, &ii, sizeof ii).data(), sizeof(InHeader) + sizeof ii);
        auto look = [&](uint64_t parent, const std::string& n) { auto q = send(ds, req(LOOKUP, parent, nullptr, 0, n)); return std::make_pair(err_of(q), q.size() >= 16 + sizeof(EntryOut) ? body<EntryOut>(q).nodeid : 0ull); };
        auto c = look(1, "C"); CHECK(c.first == 0);
        CHECK(look(1, "Z").first == -E_NOENT);
        auto win = look(c.second, "Windows"); CHECK(win.first == 0);
        MkdirIn mkd{0755, 0}; CHECK(err_of(send(ds, req(MKDIR, win.second, &mkd, sizeof mkd, "wsm-nope"))) == -E_ROFS);
        auto od2 = send(ds, req(OPENDIR, 1, &oi, sizeof oi)); uint64_t dh3 = body<OpenOut>(od2).fh;
        ReadIn rd3{dh3, 0, 4096, 0, 0, 0, 0}; auto lr = send(ds, req(READDIR, 1, &rd3, sizeof rd3)); CHECK(err_of(lr) == 0);
        bool sawC = false; for (size_t at = 16; at + sizeof(Dirent) <= lr.size();) { Dirent d; std::memcpy(&d, lr.data() + at, sizeof d); if (d.namelen == 1 && lr[at + sizeof d] == 'C') sawC = true; at += (sizeof d + d.namelen + 7) & ~size_t(7); }
        CHECK(sawC);
        auto st = send(ds, req(STATFS, 1)); CHECK(err_of(st) == 0 && body<Kstatfs>(st).blocks > 0);
    }

    // shares from a config file, with live reload
    {
        fs::path a = root / "shareA", b = root / "shareB", cfg = root / "wsmfs.conf"; fs::create_directories(a); fs::create_directories(b);
        auto writecfg = [&](bool withB) { std::ofstream o(cfg, std::ios::binary | std::ios::trunc); o << "protect_system=1" << '\n' << "share=Code|" << a.string() << "|rw" << '\n' << "protect=" << (a.parent_path() / "guarded").string() << '\n'; if (withB) o << "share=Docs|" << b.string() << "|ro" << '\n'; };
            const fs::path guarded = a.parent_path() / "guarded"; fs::create_directories(guarded); std::ofstream(guarded / "keep.txt") << "keep";
            CHECK(std::system(("mklink /J \"" + (a / "jn").string() + "\" \"" + guarded.string() + "\" >NUL").c_str()) == 0);
        writecfg(true);
        ServerOptions oc; oc.root = L"@" + cfg.wstring(); FuseServer cs(oc);
        cs.handle(req(INIT, 0, &ii, sizeof ii).data(), sizeof(InHeader) + sizeof ii);
        auto look = [&](uint64_t parent, const std::string& n) { auto q = send(cs, req(LOOKUP, parent, nullptr, 0, n)); return std::make_pair(err_of(q), q.size() >= 16 + sizeof(EntryOut) ? body<EntryOut>(q).nodeid : 0ull); };
        auto code = look(1, "Code"), docs = look(1, "Docs"); CHECK(code.first == 0 && docs.first == 0 && look(1, "C").first == -E_NOENT);
        MkdirIn mk2{0755, 0};
        CHECK(err_of(send(cs, req(MKDIR, code.second, &mk2, sizeof mk2, "made"))) == 0 && fs::exists(a / "made"));
        CHECK(err_of(send(cs, req(MKDIR, docs.second, &mk2, sizeof mk2, "nope"))) == -E_ROFS && !fs::exists(b / "nope"));
        {   // WRITE in a read-write share (WRITE has no path of its own: it used to get E_ROFS in shares/drives mode)
            CreateIn cw{2, 0644, 0, 0}; auto rc = send(cs, req(CREATE, code.second, &cw, sizeof cw, "w.txt")); CHECK(err_of(rc) == 0);
            auto we = body<EntryOut>(rc); auto wo = body<OpenOut>(rc, sizeof(EntryOut));
            const std::string pl = "hello"; std::vector<uint8_t> wb2(sizeof(WriteIn) + pl.size()); WriteIn w2{wo.fh, 0, static_cast<uint32_t>(pl.size()), 0, 0, 0, 0};
            std::memcpy(wb2.data(), &w2, sizeof w2); std::memcpy(wb2.data() + sizeof w2, pl.data(), pl.size());
            auto rw = send(cs, req(WRITE, we.nodeid, wb2.data(), wb2.size())); CHECK(err_of(rw) == 0 && body<WriteOut>(rw).size == pl.size());
            ReleaseIn rl2{wo.fh, 0, 0, 0}; send(cs, req(RELEASE, we.nodeid, &rl2, sizeof rl2));
            CHECK(fs::exists(a / "w.txt") && fs::file_size(a / "w.txt") == pl.size());
        }
        {   // a junction into a protected folder is as protected as the folder; names Win32 would rewrite are refused
            auto jn = look(code.second, "jn"); CHECK(jn.first == 0);
            CHECK(err_of(send(cs, req(MKDIR, jn.second, &mk2, sizeof mk2, "evil"))) == -E_ROFS && !fs::exists(guarded / "evil"));
            CHECK(err_of(send(cs, req(UNLINK, jn.second, nullptr, 0, "keep.txt"))) == -E_ROFS && fs::exists(guarded / "keep.txt"));
            CHECK(err_of(send(cs, req(MKDIR, code.second, &mk2, sizeof mk2, "report "))) == -E_INVAL);
            CHECK(err_of(send(cs, req(MKDIR, code.second, &mk2, sizeof mk2, "NUL.txt"))) == -E_INVAL);
            RemoveDirectoryW((a / "jn").c_str());
        }
        writecfg(false); Sleep(2600);                       // the server notices the new file within about a second
        CHECK(look(1, "Docs").first == -E_NOENT && look(1, "Code").first == 0);
        std::vector<Invalidation> inv; bool ov = false; cs.drain_invalidations(inv, 64, ov);
        bool sawAll = ov; for (auto& i : inv) if (i.kind == Invalidation::All) sawAll = true; CHECK(sawAll);
    }

    FuseServer ro(ServerOptions{root.wstring(), true, 1.0});
    ro.handle(req(INIT, 0, &ii, sizeof ii).data(), sizeof(InHeader) + sizeof ii);
    CHECK(err_of(send(ro, req(MKDIR, 1, &mk, sizeof mk, "x"))) == -E_ROFS);

    fs::remove_all(root);
    std::puts("virtiofs tests passed");
    return 0;
}
