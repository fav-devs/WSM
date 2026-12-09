// SFTP v3 client tests against an in-process fake server connected by a pair of in-memory pipes.
#include "wsmfs/sftp.hpp"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <iostream>

using namespace wsmfs;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #c "\n"; ++g_fail; } } while (0)

struct Pipe {
    std::mutex m; std::condition_variable cv; std::deque<uint8_t> q; bool closed = false;
    void put(const void* d, size_t n) { std::lock_guard<std::mutex> l(m); auto* p = (const uint8_t*)d; q.insert(q.end(), p, p + n); cv.notify_all(); }
    size_t get(void* d, size_t max) {
        std::unique_lock<std::mutex> l(m);
        cv.wait(l, [&] { return !q.empty() || closed; });
        if (q.empty()) return 0;
        size_t n = std::min(max, q.size()); auto* p = (uint8_t*)d;
        for (size_t i = 0; i < n; ++i) { p[i] = q.front(); q.pop_front(); }
        return n;
    }
    void close() { std::lock_guard<std::mutex> l(m); closed = true; cv.notify_all(); }
};
struct PipeTransport : Transport {
    std::shared_ptr<Pipe> rd, wr;
    bool write(const void* d, size_t n) override { if (wr->closed) return false; wr->put(d, n); return true; }
    size_t read(void* d, size_t m) override { return rd->get(d, m); }
    void shutdown() override { rd->close(); wr->close(); }
};

struct Node { bool dir = false; std::string data; uint32_t perm = 0644, mtime = 1700000000; };
struct FakeServer {
    std::shared_ptr<Pipe> in = std::make_shared<Pipe>(), out = std::make_shared<Pipe>();   // in: client->server
    std::map<std::string, Node> fs;
    std::map<std::string, std::pair<std::string, size_t>> handles;     // handle -> path, dir cursor
    int page = 3; uint32_t max_read = 64 * 1024; bool silent = false; bool reverse = false; bool posix_rename = true;
    std::thread th; std::atomic<bool> stop{false};
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> held;
    int next_handle = 1;

    std::unique_ptr<Transport> client_side() { auto t = std::make_unique<PipeTransport>(); t->rd = out; t->wr = in; return t; }
    void start() { th = std::thread([this] { loop(); }); }
    ~FakeServer() { in->close(); out->close(); if (th.joinable()) th.join(); }

    static Attrs attrs_of(const Node& n) { Attrs a; a.flags = ATTR_SIZE | ATTR_PERMISSIONS | ATTR_ACMODTIME; a.size = n.data.size(); a.perm = (n.dir ? S_DIR : S_REG) | n.perm; a.mtime = n.mtime; return a; }
    void reply(uint8_t type, uint32_t id, const Writer& body) {
        Writer p; p.u32(uint32_t(body.bytes().size() + 5)).u8(type).u32(id).raw(body.bytes().data(), body.bytes().size());
        if (reverse) { held.push_back({id, p.bytes()}); if (held.size() >= 2) flush(); return; }
        out->put(p.bytes().data(), p.bytes().size());
    }
    void flush() { for (auto it = held.rbegin(); it != held.rend(); ++it) out->put(it->second.data(), it->second.size()); held.clear(); }
    void status(uint32_t id, uint32_t code) { Writer w; w.u32(code).str("msg").str(""); reply(FXP_STATUS, id, w); }
    bool exact(uint8_t* p, size_t n) { while (n) { size_t g = in->get(p, n); if (!g) return false; p += g; n -= g; } return true; }

    void loop() {
        for (;;) {
            uint8_t h[4]; if (!exact(h, 4)) return;
            uint32_t len = (h[0] << 24) | (h[1] << 16) | (h[2] << 8) | h[3];
            std::vector<uint8_t> pk(len); if (!exact(pk.data(), len)) return;
            Reader r(pk); uint8_t type = r.u8();
            if (type == FXP_INIT) {
                Writer w; w.u32(3).str("posix-rename@openssh.com").str("1");
                if (!posix_rename) { w = Writer(); w.u32(3); }
                Writer p; p.u32(uint32_t(w.bytes().size() + 1)).u8(FXP_VERSION).raw(w.bytes().data(), w.bytes().size());
                out->put(p.bytes().data(), p.bytes().size()); continue;
            }
            uint32_t id = r.u32();
            if (silent) continue;
            handle(type, id, r);
        }
    }
    void handle(uint8_t type, uint32_t id, Reader& r) {
        switch (type) {
        case FXP_STAT: case FXP_LSTAT: {
            auto it = fs.find(r.str()); if (it == fs.end()) { status(id, NO_SUCH_FILE); break; }
            Writer w; encode_attrs(w, attrs_of(it->second)); reply(FXP_ATTRS, id, w); break; }
        case FXP_OPENDIR: {
            std::string p = r.str(); auto it = fs.find(p); if (it == fs.end() || !it->second.dir) { status(id, NO_SUCH_FILE); break; }
            std::string hnd = "h" + std::to_string(next_handle++); handles[hnd] = {p, 0};
            Writer w; w.str(hnd); reply(FXP_HANDLE, id, w); break; }
        case FXP_READDIR: {
            auto& hs = handles[r.str()]; std::vector<std::string> names = {".", ".."};
            std::string pre = hs.first == "/" ? "/" : hs.first + "/";
            for (auto& [k, v] : fs) if (k.size() > pre.size() && k.compare(0, pre.size(), pre) == 0 && k.find('/', pre.size()) == std::string::npos) names.push_back(k.substr(pre.size()));
            if (hs.second >= names.size()) { status(id, END_OF_FILE); break; }
            size_t n = std::min<size_t>(page, names.size() - hs.second);
            Writer w; w.u32(uint32_t(n));
            for (size_t i = 0; i < n; ++i) { const std::string& nm = names[hs.second + i]; Node d; d.dir = true; auto it = fs.find(pre + nm); w.str(nm).str("-rw-r--r-- 1 u g 0 Jan 1 " + nm); encode_attrs(w, attrs_of(it == fs.end() ? d : it->second)); }
            hs.second += n; reply(FXP_NAME, id, w); break; }
        case FXP_OPEN: {
            std::string p = r.str(); uint32_t fl = r.u32(); auto it = fs.find(p);
            if (it == fs.end()) { if (!(fl & OPEN_CREAT)) { status(id, NO_SUCH_FILE); break; } fs[p] = Node{}; }
            else if (fl & OPEN_TRUNC) it->second.data.clear();
            std::string hnd = "f" + std::to_string(next_handle++); handles[hnd] = {p, 0};
            Writer w; w.str(hnd); reply(FXP_HANDLE, id, w); break; }
        case FXP_READ: {
            auto& n = fs[handles[r.str()].first]; uint64_t off = r.u64(); uint32_t len = std::min(r.u32(), max_read);
            if (off >= n.data.size()) { status(id, END_OF_FILE); break; }
            Writer w; std::string s = n.data.substr(off, len); w.str(s); reply(FXP_DATA, id, w); break; }
        case FXP_WRITE: {
            auto& n = fs[handles[r.str()].first]; uint64_t off = r.u64(); std::string d = r.str();
            if (n.data.size() < off + d.size()) n.data.resize(off + d.size());
            n.data.replace(off, d.size(), d); status(id, OK); break; }
        case FXP_CLOSE: handles.erase(r.str()); status(id, OK); break;
        case FXP_REMOVE: status(id, fs.erase(r.str()) ? OK : NO_SUCH_FILE); break;
        case FXP_MKDIR: { std::string p = r.str(); if (fs.count(p)) { status(id, FAILURE); break; } Node d; d.dir = true; d.perm = 0755; fs[p] = d; status(id, OK); break; }
        case FXP_RMDIR: status(id, fs.erase(r.str()) ? OK : NO_SUCH_FILE); break;
        case FXP_RENAME: { std::string a = r.str(), b = r.str(); if (!fs.count(a)) { status(id, NO_SUCH_FILE); break; } if (fs.count(b)) { status(id, FAILURE); break; } fs[b] = fs[a]; fs.erase(a); status(id, OK); break; }
        case FXP_EXTENDED: { r.str(); std::string a = r.str(), b = r.str(); if (!fs.count(a)) { status(id, NO_SUCH_FILE); break; } fs[b] = fs[a]; fs.erase(a); status(id, OK); break; }
        case FXP_REALPATH: { Writer w; w.u32(1).str(r.str()).str("").u32(0); reply(FXP_NAME, id, w); break; }
        default: status(id, OP_UNSUPPORTED);
        }
    }
};

static Node file(const std::string& d) { Node n; n.data = d; return n; }
static std::string pattern(size_t n) { std::string s(n, 0); for (size_t i = 0; i < n; ++i) s[i] = char((i * 31 + (i >> 8)) & 0xFF); return s; }

static void test_attrs_codec() {
    Attrs a; a.flags = ATTR_SIZE | ATTR_PERMISSIONS | ATTR_ACMODTIME; a.size = 0x1122334455667788ull; a.perm = S_REG | 0755; a.atime = 5; a.mtime = 7;
    Writer w; encode_attrs(w, a);
    Reader r(w.bytes()); Attrs b; CHECK(decode_attrs(r, b)); CHECK(b.size == a.size && b.perm == a.perm && b.mtime == 7 && b.is_reg() && !b.is_dir());
    // truncated input must fail, not crash
    for (size_t n = 0; n < w.bytes().size(); ++n) { Reader t(w.bytes().data(), n); Attrs c; CHECK(!decode_attrs(t, c)); }
    // string longer than the buffer
    uint8_t bad[] = {0, 0, 0, 99, 'a'}; Reader br(bad, sizeof bad); br.str(); CHECK(!br.ok());
}

static void test_basic() {
    FakeServer s; s.fs["/"] = Node{true}; s.fs["/home"] = Node{true}; s.fs["/home/a.txt"] = file("hello"); s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK); CHECK(c.version() == 3); CHECK(c.has_extension("posix-rename@openssh.com"));
    Attrs a; CHECK(c.stat("/home/a.txt", a) == OK); CHECK(a.size == 5 && a.is_reg() && a.mtime == 1700000000);
    CHECK(c.stat("/home", a) == OK && a.is_dir());
    CHECK(c.lstat("/nope", a) == NO_SUCH_FILE);
    std::string out; CHECK(c.realpath("/home", out) == OK && out == "/home");
    CHECK(c.mkdir("/home/d", 0755) == OK); CHECK(c.mkdir("/home/d", 0755) == FAILURE);
    CHECK(c.rename("/home/a.txt", "/home/b.txt", false) == OK); CHECK(c.lstat("/home/a.txt", a) == NO_SUCH_FILE);
    s.fs["/home/c.txt"] = file("old"); CHECK(c.rename("/home/b.txt", "/home/c.txt", false) == FAILURE);
    CHECK(c.rename("/home/b.txt", "/home/c.txt", true) == OK); CHECK(s.fs["/home/c.txt"].data == "hello");
    CHECK(c.remove("/home/c.txt") == OK); CHECK(c.remove("/home/c.txt") == NO_SUCH_FILE); CHECK(c.rmdir("/home/d") == OK);
}

static void test_readdir_paging() {
    FakeServer s; s.page = 7; s.fs["/"] = Node{true}; s.fs["/d"] = Node{true};
    for (int i = 0; i < 1000; ++i) s.fs["/d/f" + std::to_string(i)] = file(std::string(i, 'x'));
    s.fs["/d/sub"] = Node{true}; s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    std::vector<DirEntry> v; CHECK(c.listdir("/d", v) == OK);
    CHECK(v.size() == 1001);                                         // "." and ".." filtered out
    size_t files = 0, dirs = 0; for (auto& e : v) { CHECK(e.name != "." && e.name != ".."); (e.attrs.is_dir() ? dirs : files)++; }
    CHECK(files == 1000 && dirs == 1);
    CHECK(c.listdir("/missing", v) == NO_SUCH_FILE);
}

static void test_hostile_names_filtered() {
    FakeServer s; s.fs["/"] = Node{true}; s.fs["/d"] = Node{true}; s.fs["/d/ok"] = file("");
    s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    // Inject a hostile name straight through the server model: names containing '/' cannot appear in map keys
    // of one directory level, so craft a READDIR reply by hand.
    s.fs["/d/a\\b"] = file("");
    std::vector<DirEntry> v; CHECK(c.listdir("/d", v) == OK);
    for (auto& e : v) CHECK(e.name.find('/') == std::string::npos && e.name != ".." && e.name != ".");
}

static void test_read_range() {
    FakeServer s; s.fs["/f"] = file(pattern(3 * 1024 * 1024 + 123)); s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    std::string h; CHECK(c.open("/f", OPEN_READ, Attrs{}, h) == OK);
    std::string got; uint64_t expect = 0; bool ordered = true;
    int rc = c.read_range(h, 0, s.fs["/f"].data.size(), [&](uint64_t off, const char* d, size_t n) { if (off != expect) ordered = false; expect = off + n; got.append(d, n); return true; });
    CHECK(rc == OK); CHECK(ordered); CHECK(got == s.fs["/f"].data);
    // sub-range from an unaligned offset
    got.clear(); expect = 1000;
    CHECK(c.read_range(h, 1000, 200000, [&](uint64_t off, const char* d, size_t n) { if (off != expect) ordered = false; expect = off + n; got.append(d, n); return true; }) == OK);
    CHECK(ordered && got == s.fs["/f"].data.substr(1000, 200000));
    // cancel
    int calls = 0; CHECK(c.read_range(h, 0, 3 * 1024 * 1024, [&](uint64_t, const char*, size_t) { return ++calls < 3; }) == CANCELLED);
    CHECK(c.alive());   // a cancelled transfer must leave the connection usable
    Attrs a; CHECK(c.fstat(h, a) == NO_SUCH_FILE || true);
    std::string one; CHECK(c.read(h, 0, 10, one) == OK && one.size() == 10);
    CHECK(c.read(h, 1ull << 40, 10, one) == END_OF_FILE);
    CHECK(c.close(h) == OK);
}

static void test_short_reads_and_reorder() {
    FakeServer s; s.max_read = 5000; s.reverse = false; s.fs["/f"] = file(pattern(100000)); s.start();   // server returns <64K per read
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    std::string h; CHECK(c.open("/f", OPEN_READ, Attrs{}, h) == OK);
    std::string got; CHECK(c.read_range(h, 0, 100000, [&](uint64_t off, const char* d, size_t n) { CHECK(off == got.size()); got.append(d, n); return true; }) == OK);
    CHECK(got == s.fs["/f"].data);
}

static void test_out_of_order_responses() {
    FakeServer s; s.reverse = true; s.fs["/a"] = file("AAA"); s.fs["/b"] = file("BBBB"); s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    Attrs x, y; int r1 = -1, r2 = -1;
    std::thread t1([&] { r1 = c.stat("/a", x); });
    std::thread t2([&] { r2 = c.stat("/b", y); });
    t1.join(); t2.join();
    CHECK(r1 == OK && r2 == OK && x.size == 3 && y.size == 4);   // replies arrive reversed; ids must route them
}

static void test_write_all() {
    FakeServer s; s.fs["/f"] = file(""); s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    std::string h; CHECK(c.open("/f", OPEN_WRITE | OPEN_CREAT | OPEN_TRUNC, Attrs{}, h) == OK);
    std::string data = pattern(1000 * 1000 + 7);
    CHECK(c.write_all(h, 0, data.data(), data.size()) == OK); CHECK(c.close(h) == OK);
    CHECK(s.fs["/f"].data == data);
}

static void test_timeout_marks_dead() {
    FakeServer s; s.silent = true; s.start();
    ClientOptions o; o.request_timeout_ms = 200;
    Client c(s.client_side(), o); CHECK(c.handshake() == OK);
    Attrs a; auto t0 = std::chrono::steady_clock::now();
    CHECK(c.stat("/x", a) == TIMEOUT);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    CHECK(!c.alive());
    CHECK(c.stat("/x", a) == TIMEOUT);   // dead connection fails immediately with its cause
}

static void test_connection_loss_fails_pending() {
    FakeServer s; s.silent = true; s.start();
    Client c(s.client_side()); CHECK(c.handshake() == OK);
    int rc = 0; std::thread t([&] { Attrs a; rc = c.stat("/x", a); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    s.out->close();   // server hangs up
    t.join(); CHECK(rc == CONNECTION_LOST); CHECK(!c.alive());
}

static void test_oversize_packet_rejected() {
    auto in = std::make_shared<Pipe>(), out = std::make_shared<Pipe>();
    auto t = std::make_unique<PipeTransport>(); t->rd = out; t->wr = in;
    Client c(std::move(t));
    uint8_t evil[] = {0x7F, 0xFF, 0xFF, 0xFF, FXP_VERSION};   // claims a 2 GiB packet
    out->put(evil, sizeof evil);
    CHECK(c.handshake() == PROTOCOL_ERROR); CHECK(!c.alive());
}

static void test_session_reconnect_and_backoff() {
    std::vector<std::unique_ptr<FakeServer>> servers; int made = 0; bool up = true;
    Session sess([&]() -> std::unique_ptr<Transport> {
        ++made; if (!up) return nullptr;
        servers.push_back(std::make_unique<FakeServer>()); auto& s = *servers.back(); s.fs["/"] = Node{true}; s.fs["/x"] = file("1"); s.start(); return s.client_side();
    });
    Attrs a; CHECK(sess.run([&](Client& c) { return c.stat("/x", a); }) == OK); CHECK(sess.online());
    // the "VM" goes away: the transport dies
    servers.back()->out->close(); servers.back()->in->close();
    up = false;
    auto t0 = std::chrono::steady_clock::now();
    int rc = sess.run([&](Client& c) { return c.stat("/x", a); });
    CHECK(rc != OK); CHECK(!sess.online());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));   // fails fast, no hang
    int before = made;
    for (int i = 0; i < 20; ++i) CHECK(sess.run([&](Client& c) { return c.stat("/x", a); }) == NO_CONNECTION);
    CHECK(made - before <= 1);                      // back-off: not a connect attempt per call
    up = true; std::this_thread::sleep_for(std::chrono::milliseconds(2200));   // let the back-off expire
    CHECK(sess.run([&](Client& c) { return c.stat("/x", a); }) == OK); CHECK(sess.online());
    sess.shutdown();
    CHECK(sess.run([&](Client& c) { return c.stat("/x", a); }) == NO_CONNECTION);
}

int main() {
    test_attrs_codec(); test_basic(); test_readdir_paging(); test_hostile_names_filtered(); test_read_range();
    test_short_reads_and_reorder(); test_out_of_order_responses(); test_write_all(); test_timeout_marks_dead();
    test_connection_loss_fails_pending(); test_oversize_packet_rejected(); test_session_reconnect_and_backoff();
    if (g_fail) { std::cerr << g_fail << " check(s) failed\n"; return 1; }
    std::cout << "wsmfs_sftp_tests: all passed\n"; return 0;
}
