// The Mac-side FUSE server (src/wsm-macfs-daemon/macfs_server.c) on a temporary directory, driven by the real
// FuseClient over DirectTransport, plus hand-built requests: forget accounting, read-only exports, names that must be
// refused, symlinks, and a truncated / corrupted request fuzz (the server must answer everything without crashing).
#include "test_util.hpp"
#include "wsm/macfs/fuse_client.hpp"
#include "wsm/macfs/lx_errno.hpp"
#include "wsm/fuse_abi.hpp"
#include "wsm_fs_proto.h"
extern "C" {
#include "macfs_server.h"
}

#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>
#include <fstream>

using namespace wsm::macfs;
namespace fz = wsm::virtiofs::fuse;
namespace fs = std::filesystem;

namespace {
constexpr uint32_t LX_RDONLY = 0, LX_WRONLY = 1, LX_RDWR = 2;

struct Fixture {
    t::TempDir dir;
    macfs_server* srv = nullptr;
    std::unique_ptr<DirectTransport> tr;
    std::unique_ptr<FuseClient> cl;
    explicit Fixture(ClientOptions o = {}) {
        fs::create_directories(dir.p / "home");
        fs::create_directories(dir.p / "ro");
        std::ofstream(dir.p / "ro" / "fixed.txt") << "read only";
        macfs_export ex[2] = {};
        std::snprintf(ex[0].name, sizeof ex[0].name, "Home");
        std::snprintf(ex[0].path, sizeof ex[0].path, "%s", (dir.p / "home").c_str());
        std::snprintf(ex[1].name, sizeof ex[1].name, "RO");
        std::snprintf(ex[1].path, sizeof ex[1].path, "%s", (dir.p / "ro").c_str());
        ex[1].read_only = 1;
        macfs_server_opts so{};
        so.attr_timeout_s = 1;
        so.uid = getuid();
        so.gid = getgid();
        if (macfs_server_create(ex, 2, &so, &srv) != 0) std::abort();
        tr = std::make_unique<DirectTransport>([this](const uint8_t* q, size_t n, uint8_t* r, size_t c) {
            return macfs_server_handle(srv, q, n, r, c);
        });
        cl = std::make_unique<FuseClient>(*tr, o);
    }
    ~Fixture() { cl.reset(); macfs_server_destroy(srv); }
    uint64_t server_nodes() { macfs_stats s{}; macfs_server_stats(srv, &s); return s.nodes; }
    uint64_t server_handles() { macfs_stats s{}; macfs_server_stats(srv, &s); return s.handles; }
    fs::path home() const { return dir.p / "home"; }
};

std::vector<std::string> names(const std::vector<Entry>& v) {
    std::vector<std::string> n;
    for (auto& e : v) n.push_back(e.name);
    std::sort(n.begin(), n.end());
    return n;
}

int write_all(FuseClient& c, Handle& h, uint64_t off, const std::vector<uint8_t>& d) {
    uint32_t put = 0;
    const int r = c.write(h, off, d.data(), static_cast<uint32_t>(d.size()), put);
    if (r) return r;
    return put == d.size() ? 0 : -lx::IO;
}
}  // namespace

TEST(init_and_root) {
    Fixture f;
    CHECK_EQ(f.cl->connect(), 0);
    CHECK(f.cl->wsm_ext());
    std::vector<Entry> v;
    CHECK_EQ(f.cl->list("", v), 0);
    CHECK((names(v) == std::vector<std::string>{"Home", "RO"}));
    Attr a;
    CHECK_EQ(f.cl->stat("", a), 0);
    CHECK(a.is_dir());
    CHECK_EQ(f.cl->stat("Home", a), 0);
    CHECK(a.is_dir());
    CHECK_EQ(f.cl->stat("Nope", a), -lx::NOENT);
    Statfs sf;
    CHECK_EQ(f.cl->statfs(sf), 0);
    CHECK(sf.blocks > 0);
}

TEST(create_write_read_big) {
    Fixture f;
    Handle h;
    Attr a;
    CHECK_EQ(f.cl->create("Home/big.bin", 0644, LX_RDWR, h, a), 0);
    CHECK(a.is_reg());
    std::vector<uint8_t> data(3 * 1024 * 1024 + 123);
    std::mt19937 rng(1);
    for (auto& b : data) b = uint8_t(rng());
    CHECK_EQ(write_all(*f.cl, h, 0, data), 0);
    std::vector<uint8_t> back(data.size() + 100);
    uint32_t got = 0;
    CHECK_EQ(f.cl->read(h, 0, back.data(), uint32_t(back.size()), got), 0);
    CHECK_EQ(got, uint32_t(data.size()));
    CHECK(std::memcmp(back.data(), data.data(), data.size()) == 0);
    CHECK_EQ(f.cl->fsync(h), 0);
    CHECK_EQ(f.cl->release(h), 0);
    CHECK_EQ(f.cl->stat("Home/big.bin", a), 0);
    CHECK_EQ(a.size, uint64_t(data.size()));
    CHECK_EQ(fs::file_size(f.home() / "big.bin"), uintmax_t(data.size()));
    // exclusive create of an existing file fails
    CHECK_EQ(f.cl->create("Home/big.bin", 0644, LX_RDWR, h, a), -lx::EXIST);
    // read at an offset past the end
    CHECK_EQ(f.cl->open("Home/big.bin", LX_RDONLY, h, a), 0);
    CHECK_EQ(f.cl->read(h, data.size() + 10, back.data(), 100, got), 0);
    CHECK_EQ(got, 0u);
    CHECK_EQ(f.cl->read(h, 1000, back.data(), 10, got), 0);
    CHECK(got == 10 && std::memcmp(back.data(), data.data() + 1000, 10) == 0);
    f.cl->release(h);
    CHECK_EQ(f.server_handles(), 0ull);
}

TEST(dirs_rename_unlink) {
    Fixture f;
    Attr a;
    Handle h;
    CHECK_EQ(f.cl->mkdir("Home/d", 0755, a), 0);
    CHECK_EQ(f.cl->mkdir("Home/d", 0755, a), -lx::EXIST);
    CHECK_EQ(f.cl->create("Home/d/x.txt", 0644, LX_WRONLY, h, a), 0);
    f.cl->release(h);
    CHECK_EQ(f.cl->create("Home/y.txt", 0644, LX_WRONLY, h, a), 0);
    f.cl->release(h);
    CHECK_EQ(f.cl->rmdir("Home/d"), -lx::NOTEMPTY);
    // no-replace rename onto an existing name fails; replace works
    CHECK_EQ(f.cl->rename("Home/y.txt", "Home/d/x.txt", false), -lx::EXIST);
    CHECK_EQ(f.cl->rename("Home/y.txt", "Home/d/x.txt", true), 0);
    CHECK(!fs::exists(f.home() / "y.txt"));
    CHECK_EQ(f.cl->stat("Home/y.txt", a), -lx::NOENT);
    // rename a directory: paths below it follow
    CHECK_EQ(f.cl->rename("Home/d", "Home/e", false), 0);
    CHECK_EQ(f.cl->stat("Home/e/x.txt", a), 0);
    CHECK_EQ(f.cl->stat("Home/d/x.txt", a), -lx::NOENT);
    std::vector<Entry> v;
    CHECK_EQ(f.cl->list("Home/e", v), 0);
    CHECK((names(v) == std::vector<std::string>{"x.txt"}));
    CHECK_EQ(f.cl->unlink("Home/e/x.txt"), 0);
    CHECK_EQ(f.cl->rmdir("Home/e"), 0);
    CHECK_EQ(f.cl->list("Home", v), 0);
    CHECK(v.empty());
    // renaming across exports is refused (it would be a copy)
    CHECK_EQ(f.cl->create("Home/z", 0644, LX_WRONLY, h, a), 0);
    f.cl->release(h);
    CHECK(f.cl->rename("Home/z", "RO/z", false) != 0);
    CHECK(fs::exists(f.home() / "z"));
}

TEST(setattr_truncate_times) {
    Fixture f;
    Handle h;
    Attr a;
    CHECK_EQ(f.cl->create("Home/t", 0644, LX_RDWR, h, a), 0);
    CHECK_EQ(write_all(*f.cl, h, 0, std::vector<uint8_t>(5000, 7)), 0);
    SetAttr s;
    s.set_size = true;
    s.size = 100;
    CHECK_EQ(f.cl->setattr("Home/t", &h, s, a), 0);
    CHECK_EQ(a.size, 100ull);
    f.cl->release(h);
    SetAttr m;
    m.set_mtime = true;
    m.mtime_ns = 1500000000123456789LL;
    CHECK_EQ(f.cl->setattr("Home/t", nullptr, m, a), 0);
    CHECK_EQ(a.mtime_ns, 1500000000123456789LL);
    struct stat st;
    CHECK_EQ(::stat((f.home() / "t").c_str(), &st), 0);
    CHECK_EQ((long long)st.st_mtim.tv_sec, 1500000000LL);
    SetAttr md;
    md.set_mode = true;
    md.mode = 0444;
    CHECK_EQ(f.cl->setattr("Home/t", nullptr, md, a), 0);
    CHECK_EQ(a.mode & 0777u, 0444u);
    CHECK(a.nowrite() || getuid() == 0);   // root may write anything: the hint follows the real permission
}

TEST(symlinks) {
    Fixture f;
    Attr a;
    CHECK_EQ(f.cl->symlink("Home/ln", "target/../x", a), 0);
    CHECK(a.is_link());
    std::string tgt;
    CHECK_EQ(f.cl->readlink("Home/ln", tgt), 0);
    CHECK(tgt == "target/../x");
    CHECK_EQ(f.cl->stat("Home/ln", a), 0);
    CHECK(a.is_link());   // never followed
    // a symlink to a directory outside the export is a link, and nothing below it can be reached
    fs::create_directories(f.dir.p / "outside");
    std::ofstream(f.dir.p / "outside" / "secret") << "s";
    fs::create_directory_symlink(f.dir.p / "outside", f.home() / "out");
    CHECK_EQ(f.cl->stat("Home/out", a), 0);
    CHECK(a.is_link());
    CHECK(f.cl->stat("Home/out/secret", a) != 0);
    std::vector<Entry> v;
    CHECK(f.cl->list("Home/out", v) != 0);
    Handle h;
    CHECK_EQ(f.cl->open("Home/out", LX_RDONLY, h, a), 0);   // the link itself (a reparse point on Windows): no data handle
    CHECK_EQ(h.fh, 0ull);
    CHECK_EQ(f.cl->unlink("Home/ln"), 0);
    CHECK(fs::exists(f.dir.p / "outside" / "secret"));
}

TEST(read_only_export) {
    Fixture f;
    Attr a;
    Handle h;
    CHECK_EQ(f.cl->stat("RO/fixed.txt", a), 0);
    CHECK(a.nowrite());
    CHECK_EQ(f.cl->create("RO/new", 0644, LX_WRONLY, h, a), -lx::ROFS);
    CHECK_EQ(f.cl->mkdir("RO/dir", 0755, a), -lx::ROFS);
    CHECK_EQ(f.cl->unlink("RO/fixed.txt"), -lx::ROFS);
    CHECK_EQ(f.cl->open("RO/fixed.txt", LX_RDWR, h, a), -lx::ROFS);
    CHECK_EQ(f.cl->open("RO/fixed.txt", LX_RDONLY, h, a), 0);
    char buf[32] = {};
    uint32_t got = 0;
    CHECK_EQ(f.cl->read(h, 0, reinterpret_cast<uint8_t*>(buf), sizeof buf, got), 0);
    CHECK(std::string(buf, got) == "read only");
    f.cl->release(h);
    SetAttr s;
    s.set_size = true;
    CHECK_EQ(f.cl->setattr("RO/fixed.txt", nullptr, s, a), -lx::ROFS);
    CHECK(fs::exists(f.dir.p / "ro" / "fixed.txt"));
}

TEST(metadata_hidden_and_external_changes) {
    Fixture f;
    std::ofstream(f.home() / ".DS_Store") << "x";
    std::ofstream(f.home() / "._a") << "x";
    std::ofstream(f.home() / "a") << "12345";
    std::vector<Entry> v;
    CHECK_EQ(f.cl->list("Home", v), 0);
    CHECK((names(v) == std::vector<std::string>{"a"}));
    Attr a;
    CHECK_EQ(f.cl->stat("Home/a", a), 0);
    CHECK_EQ(a.size, 5ull);
    // a change on the Mac side, then the change feed invalidates the path
    std::ofstream(f.home() / "a", std::ios::app) << "678";
    std::ofstream(f.home() / "b") << "";
    f.cl->invalidate("Home/a", false);
    CHECK_EQ(f.cl->stat("Home/a", a), 0);
    CHECK_EQ(a.size, 8ull);
    f.cl->invalidate("Home", true);
    CHECK_EQ(f.cl->list("Home", v), 0);
    CHECK((names(v) == std::vector<std::string>{"a", "b"}));
}

TEST(large_directory) {
    Fixture f;
    fs::create_directories(f.home() / "many");
    for (int i = 0; i < 5000; ++i) std::ofstream(f.home() / "many" / ("file-with-a-longish-name-" + std::to_string(i)));
    std::vector<Entry> v;
    CHECK_EQ(f.cl->list("Home/many", v), 0);
    CHECK_EQ(v.size(), size_t(5000));
    // attributes came with the listing: a stat is a cache hit
    const auto before = f.cl->stats().requests;
    Attr a;
    CHECK_EQ(f.cl->stat("Home/many/file-with-a-longish-name-4321", a), 0);
    CHECK_EQ(f.cl->stats().requests, before);
}

TEST(forget_accounting) {
    ClientOptions o;
    o.max_nodes = 50;
    Fixture f(o);
    for (int i = 0; i < 300; ++i) {
        Handle h;
        Attr a;
        CHECK_EQ(f.cl->create("Home/f" + std::to_string(i), 0644, LX_WRONLY, h, a), 0);
        CHECK_EQ(f.cl->release(h), 0);
    }
    f.cl->flush_forgets();
    // the client keeps at most max_nodes referenced; the server holds exactly what the client did not forget
    CHECK(f.cl->node_count() <= 300);
    const uint64_t refs = f.cl->outstanding_lookups();
    CHECK(refs <= 60);
    CHECK(f.server_nodes() <= 60 + 2);
    CHECK_EQ(f.server_handles(), 0ull);
}

TEST(session_change_reopens_handles) {
    Fixture f;
    Handle h;
    Attr a;
    CHECK_EQ(f.cl->create("Home/s", 0644, LX_RDWR, h, a), 0);
    CHECK_EQ(write_all(*f.cl, h, 0, {1, 2, 3}), 0);
    // the server lost all state (a new daemon): new server object, new session
    macfs_server* old = f.srv;
    macfs_export ex = {};
    std::snprintf(ex.name, sizeof ex.name, "Home");
    std::snprintf(ex.path, sizeof ex.path, "%s", f.home().c_str());
    macfs_server_opts so{};
    so.attr_timeout_s = 1;
    CHECK_EQ(macfs_server_create(&ex, 1, &so, &f.srv), 0);
    macfs_server_destroy(old);
    f.tr->bump_session();
    CHECK_EQ(write_all(*f.cl, h, 3, {4, 5}), 0);   // the handle is reopened transparently
    uint8_t buf[8];
    uint32_t got = 0;
    CHECK_EQ(f.cl->read(h, 0, buf, 8, got), 0);
    CHECK(got == 5 && buf[0] == 1 && buf[4] == 5);
    CHECK_EQ(f.cl->release(h), 0);
    CHECK_EQ(f.cl->stats().reopens, 1ull);
}

// ---- hand-built requests -----------------------------------------------------------------------------------------
namespace {
struct Raw {
    macfs_server* s;
    std::vector<uint8_t> rsp = std::vector<uint8_t>(1 << 20);
    uint64_t unique = 100;
    // returns error (0 or negative) and the payload
    int call(uint32_t op, uint64_t node, const std::vector<uint8_t>& arg, std::vector<uint8_t>* out = nullptr, size_t cap = 0) {
        std::vector<uint8_t> req(sizeof(fz::InHeader) + arg.size());
        fz::InHeader h{};
        h.len = uint32_t(req.size());
        h.opcode = op;
        h.unique = ++unique;
        h.nodeid = node;
        std::memcpy(req.data(), &h, sizeof h);
        if (!arg.empty()) std::memcpy(req.data() + sizeof h, arg.data(), arg.size());
        const size_t n = macfs_server_handle(s, req.data(), req.size(), rsp.data(), cap ? cap : rsp.size());
        if (n == 0) return 1;   // no reply
        fz::OutHeader oh;
        std::memcpy(&oh, rsp.data(), sizeof oh);
        if (oh.len != n || oh.unique != h.unique) return -9999;
        if (out) out->assign(rsp.begin() + sizeof oh, rsp.begin() + n);
        return oh.error;
    }
};
std::vector<uint8_t> str_arg(const std::string& s) { std::vector<uint8_t> v(s.begin(), s.end()); v.push_back(0); return v; }
template <class T> std::vector<uint8_t> pod(const T& v) { std::vector<uint8_t> o(sizeof v); std::memcpy(o.data(), &v, sizeof v); return o; }
}  // namespace

TEST(raw_names_refused) {
    Fixture f;
    Raw r{f.srv};
    fz::InitIn ii{7, 31, 0, 0};
    CHECK_EQ(r.call(fz::INIT, 0, pod(ii)), 0);
    std::vector<uint8_t> out;
    CHECK_EQ(r.call(fz::LOOKUP, 1, str_arg("Home"), &out), 0);
    fz::EntryOut eo;
    std::memcpy(&eo, out.data(), sizeof eo);
    const uint64_t home = eo.nodeid;
    for (const char* bad : {"..", ".", "", "a/b", "../ro"}) CHECK(r.call(fz::LOOKUP, home, str_arg(bad)) < 0);
    CHECK(r.call(fz::LOOKUP, 1, str_arg("..")) < 0);
    // name not NUL-terminated within the request
    CHECK(r.call(fz::LOOKUP, home, std::vector<uint8_t>{'a', 'b'}) < 0);
    // LOOKUP_PATH never climbs out
    for (const char* bad : {"../ro/fixed.txt", "x/../../ro", "/etc", "a//b"}) CHECK(r.call(WSMFS_REV_OP_LOOKUP_PATH, home, str_arg(bad)) < 0);
    // unknown nodeids and opcodes
    CHECK(r.call(fz::GETATTR, 987654321, pod(fz::GetattrIn{})) < 0);
    CHECK_EQ(r.call(9999, 1, {}), -38);    // ENOSYS
    CHECK_EQ(r.call(fz::SETXATTR, home, str_arg("user.x")), -38);   // xattrs are off
    CHECK_EQ(r.call(fz::LISTXATTR, home, pod(fz::GetattrIn{})), -38);
    // a reply larger than the capacity becomes an error, never an overflow
    CHECK(r.call(fz::LOOKUP, 1, str_arg("Home"), nullptr, sizeof(fz::OutHeader) + 8) < 0);
    // one lookup reference was taken on Home; forgetting it twice is harmless
    fz::ForgetIn fi{1};
    CHECK_EQ(r.call(fz::FORGET, home, pod(fi)), 1);
    CHECK_EQ(r.call(fz::FORGET, home, pod(fi)), 1);
    CHECK(r.call(fz::GETATTR, home, pod(fz::GetattrIn{})) < 0);   // forgotten: the id is gone
}

TEST(raw_fuzz_truncated_and_corrupted) {
    Fixture f;
    std::ofstream(f.home() / "file") << "hello";
    fs::create_directories(f.home() / "dir");
    Raw r{f.srv};
    fz::InitIn ii{7, 31, 0, 0};
    r.call(fz::INIT, 0, pod(ii));
    std::vector<uint8_t> out;
    r.call(fz::LOOKUP, 1, str_arg("Home"), &out);
    fz::EntryOut eo;
    std::memcpy(&eo, out.data(), sizeof eo);
    const uint64_t home = eo.nodeid;
    // a catalogue of plausible requests
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> cat;
    cat.push_back({fz::LOOKUP, str_arg("file")});
    cat.push_back({WSMFS_REV_OP_LOOKUP_PATH, str_arg("dir")});
    cat.push_back({fz::GETATTR, pod(fz::GetattrIn{})});
    cat.push_back({fz::OPEN, pod(fz::OpenIn{0, 0})});
    cat.push_back({fz::OPENDIR, pod(fz::OpenIn{0, 0})});
    fz::ReadIn rd{};
    rd.size = 4096;
    cat.push_back({fz::READ, pod(rd)});
    cat.push_back({fz::READDIRPLUS, pod(rd)});
    cat.push_back({WSMFS_REV_OP_READDIRX, pod(rd)});
    fz::WriteIn wi{};
    wi.size = 1000;
    cat.push_back({fz::WRITE, pod(wi)});
    fz::SetattrIn sa{};
    sa.valid = fz::FATTR_MTIME;
    cat.push_back({fz::SETATTR, pod(sa)});
    {
        auto a = pod(fz::CreateIn{0101, 0644, 0, 0});
        auto n = str_arg("fz");
        a.insert(a.end(), n.begin(), n.end());
        cat.push_back({fz::CREATE, a});
        auto m = pod(fz::MkdirIn{0755, 0});
        auto mn = str_arg("fzd");
        m.insert(m.end(), mn.begin(), mn.end());
        cat.push_back({fz::MKDIR, m});
        auto rn = pod(fz::Rename2In{home, 1, 0});
        auto a1 = str_arg("fz"), a2 = str_arg("fz2");
        rn.insert(rn.end(), a1.begin(), a1.end());
        rn.insert(rn.end(), a2.begin(), a2.end());
        cat.push_back({fz::RENAME2, rn});
        auto sl = str_arg("lnk");
        auto st = str_arg("t");
        sl.insert(sl.end(), st.begin(), st.end());
        cat.push_back({fz::SYMLINK, sl});
        fz::BatchForgetIn bf{1000000, 0};
        cat.push_back({fz::BATCH_FORGET, pod(bf)});
    }
    cat.push_back({fz::UNLINK, str_arg("fz2")});
    cat.push_back({fz::STATFS, {}});
    cat.push_back({fz::RELEASE, pod(fz::ReleaseIn{12345, 0, 0, 0})});
    cat.push_back({fz::FSYNC, pod(fz::FsyncIn{777, 0, 0})});
    std::mt19937 rng(7);
    std::vector<uint8_t> rsp(1 << 20);
    uint64_t n_req = 0;
    for (int round = 0; round < 200; ++round) {
        for (auto& [op, arg] : cat) {
            std::vector<uint8_t> req(sizeof(fz::InHeader) + arg.size() + (op == fz::WRITE ? 1000 : 0));
            fz::InHeader h{};
            h.len = uint32_t(req.size());
            h.opcode = op;
            h.unique = ++n_req;
            h.nodeid = (rng() % 4 == 0) ? (rng() % 50) : home;
            std::memcpy(req.data(), &h, sizeof h);
            if (!arg.empty()) std::memcpy(req.data() + sizeof h, arg.data(), arg.size());
            // corrupt: random flips in the argument, a header length that lies, and truncation
            if (rng() % 2) for (int k = 0; k < 3 && arg.size(); ++k) req[sizeof h + rng() % arg.size()] ^= uint8_t(1u << (rng() % 8));
            if (rng() % 4 == 0) { uint32_t bogus = uint32_t(rng()); std::memcpy(req.data(), &bogus, 4); }
            size_t len = req.size();
            if (rng() % 2) len = rng() % (req.size() + 1);
            const size_t cap = (rng() % 3 == 0) ? (rng() % 256) : rsp.size();
            const size_t n = macfs_server_handle(f.srv, req.data(), len, rsp.data(), cap);
            if (n > cap) t::fail(__FILE__, __LINE__, "reply exceeds capacity");
            if (n >= sizeof(fz::OutHeader)) {
                fz::OutHeader oh;
                std::memcpy(&oh, rsp.data(), sizeof oh);
                if (oh.len != n) t::fail(__FILE__, __LINE__, "reply length mismatch");
                if (oh.error > 0 || oh.error < -4095) t::fail(__FILE__, __LINE__, "bad errno");
            }
        }
    }
    // the files outside the export are untouched and the server still works
    Fixture* fp = &f;
    Attr a;
    CHECK_EQ(fp->cl->stat("RO/fixed.txt", a), 0);
    CHECK(fs::exists(f.dir.p / "ro" / "fixed.txt"));
}

TEST(config_parser) {
    macfs_export ex[8];
    char user[64], err[256];
    int n = macfs_parse_config("home=1\ndisk=1\nread_only=0\nfolder=Projects|/opt/p|ro\nuser=alice\nletter=M\n", "/Users/alice", ex, 8,
                               user, sizeof user, err, sizeof err);
    CHECK_EQ(n, 3);
    CHECK(std::string(ex[0].name) == "Home" && std::string(ex[0].path) == "/Users/alice" && !ex[0].read_only);
    CHECK(std::string(ex[1].path) == "/");
    CHECK(std::string(ex[2].name) == "Projects" && ex[2].read_only);
    CHECK(std::string(user) == "alice");
    n = macfs_parse_config("home=1\nread_only=1\n", "/Users/a", ex, 8, user, sizeof user, err, sizeof err);
    CHECK(n == 1 && ex[0].read_only);
    CHECK_EQ(macfs_parse_config("folder=Bad/Name|/x|rw\n", "/h", ex, 8, user, sizeof user, err, sizeof err), -1);
    CHECK_EQ(macfs_parse_config("folder=X|relative|rw\n", "/h", ex, 8, user, sizeof user, err, sizeof err), -1);
    CHECK_EQ(macfs_parse_config("folder=..|/x|rw\n", "/h", ex, 8, user, sizeof user, err, sizeof err), -1);
    CHECK_EQ(macfs_parse_config("home=1\nfolder=Home|/x|rw\n", "/h", ex, 8, user, sizeof user, err, sizeof err), -1);   // duplicate name
}

TEST_MAIN()
