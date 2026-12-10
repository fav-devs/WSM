// wsm-macfsd's portable logic (src/wsm-macfs-daemon/macfsd_core.c): the plan (target user + exports) from the config
// and the console user, status/info text, the config peek, and the FSEvents -> change-event translation. The macOS parts
// (user client, FSEvents, console user, Full Disk Access) are built and run on the Mac only.
#include "test_util.hpp"
#include "wsm_rev_ring.h"
extern "C" {
#include "macfsd.h"
#include "macfs_server.h"
}

#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {
// Some user other than root with an absolute home, as the console user / user= of the tests.
bool some_user(std::string& name, uint32_t& uid, std::string& home) {
    setpwent();
    for (passwd* p = getpwent(); p; p = getpwent()) {
        if (p->pw_uid != 0 && p->pw_dir && p->pw_dir[0] == '/') {
            name = p->pw_name;
            uid = p->pw_uid;
            home = p->pw_dir;
            endpwent();
            return true;
        }
    }
    endpwent();
    return false;
}

struct Posted { uint32_t kind; std::string path; };
int collect(void* ctx, uint32_t kind, const char* path, size_t len, uint32_t) {
    static_cast<std::vector<Posted>*>(ctx)->push_back({kind, std::string(path, len)});
    return 0;
}
bool has(const std::vector<Posted>& v, uint32_t kind, const std::string& p) {
    for (auto& e : v) if (e.kind == kind && e.path == p) return true;
    return false;
}
}  // namespace

TEST(plan_nobody_without_user) {
    macfsd_plan p;
    char err[256];
    CHECK_EQ(macfsd_make_plan("", 0, 0, &p, err, sizeof err), 0);
    CHECK(!p.user.known);
    CHECK_EQ(p.user.uid, MACFSD_NOBODY);
    CHECK_EQ(p.nex, 1);
    CHECK(std::string(p.ex[0].name) == "Macintosh HD");
    CHECK(std::string(p.ex[0].path) == "/");
    CHECK(p.ex[0].read_only);
    // a root console counts as nobody: never serve as root
    CHECK_EQ(macfsd_make_plan("home=1\n", 1, 0, &p, err, sizeof err), 0);
    CHECK(!p.user.known);
    CHECK_EQ(p.nex, 1);
}

TEST(plan_console_and_configured_user) {
    std::string name, home;
    uint32_t uid = 0;
    if (!some_user(name, uid, home)) { std::fprintf(stderr, "  (no non-root user: skipped)\n"); return; }
    macfsd_plan p;
    char err[256];
    CHECK_EQ(macfsd_make_plan(nullptr, 1, uid, &p, err, sizeof err), 0);   // defaults: home=1
    CHECK(p.user.known);
    CHECK_EQ(p.user.uid, uid);
    CHECK_EQ(p.nex, 1);
    CHECK(std::string(p.ex[0].name) == "Home");
    CHECK(std::string(p.ex[0].path) == home);
    CHECK(!p.ex[0].read_only);

    std::string cfg = "# from Windows\nmount=M:\nhide_mac_files=1\nhome=1\ndisk=1\nread_only=0\n"
                      "folder=Projects|/srv/projects|ro\nuser=" + name + "\n";
    CHECK_EQ(macfsd_make_plan(cfg.c_str(), 0, 0, &p, err, sizeof err), 0);   // user= wins over "nobody at the console"
    CHECK(p.user.known);
    CHECK_EQ(p.user.uid, uid);
    CHECK_EQ(p.nex, 3);
    CHECK(std::string(p.ex[1].name) == "Macintosh HD");
    CHECK(!p.ex[1].read_only);
    CHECK(std::string(p.ex[2].name) == "Projects");
    CHECK(p.ex[2].read_only);

    std::string by_uid = "user=" + std::to_string(uid) + "\nhome=0\n";
    CHECK_EQ(macfsd_make_plan(by_uid.c_str(), 0, 0, &p, err, sizeof err), 0);
    CHECK_EQ(p.user.uid, uid);
    CHECK_EQ(p.nex, 0);

    macfsd_plan a, b;
    CHECK_EQ(macfsd_make_plan("home=1\n", 1, uid, &a, err, sizeof err), 0);
    CHECK_EQ(macfsd_make_plan("", 1, uid, &b, err, sizeof err), 0);
    CHECK(macfsd_plan_same_user(&a, &b));
    CHECK(macfsd_plan_same_exports(&a, &b));
    CHECK_EQ(macfsd_make_plan("disk=1\n", 1, uid, &b, err, sizeof err), 0);
    CHECK(macfsd_plan_same_user(&a, &b));
    CHECK(!macfsd_plan_same_exports(&a, &b));
    CHECK_EQ(macfsd_make_plan("", 0, 0, &b, err, sizeof err), 0);
    CHECK(!macfsd_plan_same_user(&a, &b));
}

TEST(plan_errors) {
    macfsd_plan p;
    char err[256];
    CHECK_EQ(macfsd_make_plan("user=root\n", 1, 501, &p, err, sizeof err), -1);
    CHECK(std::string(err).find("root") != std::string::npos);
    CHECK_EQ(macfsd_make_plan("user=0\n", 1, 501, &p, err, sizeof err), -1);
    CHECK_EQ(macfsd_make_plan("user=no-such-user-wsm-test\n", 1, 501, &p, err, sizeof err), -1);
    CHECK(std::string(err).find("no such user") != std::string::npos);
    CHECK_EQ(macfsd_make_plan("colour=blue\n", 0, 0, &p, err, sizeof err), -1);
    CHECK(err[0] != 0);
    CHECK_EQ(macfsd_make_plan("folder=X|relative|rw\n", 0, 0, &p, err, sizeof err), -1);
}

TEST(status_and_info) {
    char msg[512], info[256];
    uint32_t st = macfsd_compose_status(1, 0, 0, "", msg, sizeof msg);
    CHECK_EQ(st, WSMFS_REV_GS_SERVING);
    CHECK(msg[0] == 0);
    st = macfsd_compose_status(1, 1, 1, "unknown setting: x", msg, sizeof msg);
    CHECK_EQ(st, WSMFS_REV_GS_SERVING | WSMFS_REV_GS_NEED_FDA | WSMFS_REV_GS_NO_USER | WSMFS_REV_GS_CONFIG_BAD);
    CHECK(std::string(msg).find("Full Disk Access") != std::string::npos);
    CHECK(std::string(msg).find("WsmMacFS.app") != std::string::npos);
    CHECK(std::string(msg).find("unknown setting: x") != std::string::npos);
    CHECK(strlen(msg) < sizeof msg);

    macfsd_plan p{};
    p.user.known = 1;
    p.user.uid = 501;
    snprintf(p.user.home, sizeof p.user.home, "/Users/someone");
    p.nex = 2;
    snprintf(p.ex[0].name, sizeof p.ex[0].name, "Home");
    snprintf(p.ex[0].path, sizeof p.ex[0].path, "/Users/someone");
    snprintf(p.ex[1].name, sizeof p.ex[1].name, "Macintosh HD");
    snprintf(p.ex[1].path, sizeof p.ex[1].path, "/");
    p.ex[1].read_only = 1;
    macfsd_format_info(info, sizeof info, &p, "copyback");
    CHECK(std::string(info) == std::string("wsm-macfsd ") + MACFSD_VERSION + "; exports Home, Macintosh HD (read-only); cache copyback");
    CHECK(std::string(info).find("someone") == std::string::npos);   // never the user name
    char tiny[16];
    macfsd_format_info(tiny, sizeof tiny, &p, "copyback");
    CHECK(strlen(tiny) == sizeof tiny - 1);
}

TEST(peek_config) {
    std::vector<uint8_t> region(WSMFS_REV_SLOT_BASE, 0);
    auto* h = wsmr_hdr(region.data());
    char buf[WSMFS_REV_CONFIG_MAX + 1];
    uint32_t gen = 0;
    buf[0] = 0;
    CHECK_EQ(macfsd_peek_config(region.data(), &gen, buf, sizeof buf), 0);   // never written
    snprintf(h->config, sizeof h->config, "home=1\ndisk=1\n");
    h->config_gen = 7;
    CHECK_EQ(macfsd_peek_config(region.data(), &gen, buf, sizeof buf), 1);
    CHECK_EQ(gen, 7u);
    CHECK(std::string(buf) == "home=1\ndisk=1\n");
    CHECK_EQ(macfsd_peek_config(region.data(), &gen, buf, sizeof buf), 0);
    memset(h->config, 'x', sizeof h->config);                                // not terminated: bounded
    h->config_gen = 8;
    CHECK_EQ(macfsd_peek_config(region.data(), &gen, buf, sizeof buf), 1);
    CHECK_EQ(strlen(buf), (size_t)WSMFS_REV_CONFIG_MAX);
}

TEST(watch_roots) {
    t::TempDir d;
    fs::create_directories(d.p / "real" / "sub");
    fs::create_directory_symlink(d.p / "real", d.p / "link");
    macfs_export ex[4]{};
    snprintf(ex[0].name, sizeof ex[0].name, "A");
    snprintf(ex[0].path, sizeof ex[0].path, "%s/", (d.p / "link").c_str());
    snprintf(ex[1].name, sizeof ex[1].name, "B");
    snprintf(ex[1].path, sizeof ex[1].path, "%s", (d.p / "real" / "sub").c_str());
    snprintf(ex[2].name, sizeof ex[2].name, "C");
    snprintf(ex[2].path, sizeof ex[2].path, "%s", (d.p / "real").c_str());
    macfsd_watchset ws;
    macfsd_watchset_build(&ws, ex, 3);
    const std::string real = fs::canonical(d.p / "real").string();
    CHECK(std::string(ws.path[0]) == (d.p / "link").string());   // trailing '/' dropped
    CHECK(std::string(ws.real[0]) == real);
    const char* roots[8];
    int n = macfsd_watch_roots(&ws, roots, 8);
    CHECK_EQ(n, 1);                                               // link == real, sub is below it
    if (n == 1) CHECK(std::string(roots[0]) == real);

    snprintf(ex[3].name, sizeof ex[3].name, "Macintosh HD");
    snprintf(ex[3].path, sizeof ex[3].path, "/");
    macfsd_watchset_build(&ws, ex, 4);
    n = macfsd_watch_roots(&ws, roots, 8);
    CHECK_EQ(n, 1);
    if (n == 1) CHECK(std::string(roots[0]) == "/");
}

TEST(translate_events) {
    t::TempDir d;
    fs::create_directories(d.p / "home" / "docs");
    fs::create_directory_symlink(d.p / "home", d.p / "homelink");
    const std::string home = fs::canonical(d.p / "home").string();
    macfs_export ex[2]{};
    snprintf(ex[0].name, sizeof ex[0].name, "Home");
    snprintf(ex[0].path, sizeof ex[0].path, "%s", (d.p / "homelink").c_str());   // FSEvents reports the resolved path
    snprintf(ex[1].name, sizeof ex[1].name, "Macintosh HD");
    snprintf(ex[1].path, sizeof ex[1].path, "/");
    ex[1].read_only = 1;
    macfs_server_opts so{};
    macfs_server* srv = nullptr;
    CHECK_EQ(macfs_server_create(ex, 2, &so, &srv), 0);
    if (!srv) return;
    macfsd_watchset ws;
    macfsd_watchset_build(&ws, ex, 2);
    std::vector<Posted> got;

    {   // a file in the home: once per export that contains it; repeats are folded
        std::string f = home + "/docs/a.txt";
        const char* paths[] = {f.c_str(), f.c_str(), "/etc/hosts", "relative/ignored"};
        uint32_t evf[] = {0, 0, 0, 0}, raw[] = {0x10400, 0x10400, 0x400, 0};
        size_t n = macfsd_translate_events(srv, &ws, 4, paths, evf, raw, collect, &got);
        CHECK_EQ(n, 3u);
        CHECK(has(got, WSMFS_REV_EV_CHANGED, "Home/docs/a.txt"));
        CHECK(has(got, WSMFS_REV_EV_CHANGED, "Macintosh HD" + home + "/docs/a.txt"));
        CHECK(has(got, WSMFS_REV_EV_CHANGED, "Macintosh HD/etc/hosts"));
    }
    got.clear();
    {   // MustScanSubDirs and mounts -> SUBTREE; the export root itself; HistoryDone ignored
        std::string docs = home + "/docs";
        const char* paths[] = {home.c_str(), docs.c_str(), "/"};
        uint32_t evf[] = {MACFSD_EVF_SUBTREE, MACFSD_EVF_MOUNT, MACFSD_EVF_IGNORE};
        macfsd_translate_events(srv, &ws, 3, paths, evf, nullptr, collect, &got);
        CHECK(has(got, WSMFS_REV_EV_SUBTREE, "Home"));
        CHECK(has(got, WSMFS_REV_EV_SUBTREE, "Home/docs"));
        CHECK_EQ(got.size(), 4u);
    }
    got.clear();
    {   // lost events or a moved root: one EV_ALL, nothing else
        std::string f = home + "/x";
        const char* paths[] = {f.c_str(), f.c_str()};
        uint32_t evf[] = {0, MACFSD_EVF_DROPPED};
        CHECK_EQ(macfsd_translate_events(srv, &ws, 2, paths, evf, nullptr, collect, &got), 1u);
        CHECK_EQ(got.size(), 1u);
        CHECK(has(got, WSMFS_REV_EV_ALL, ""));
        got.clear();
        evf[1] = MACFSD_EVF_ROOT;
        macfsd_translate_events(srv, &ws, 2, paths, evf, nullptr, collect, &got);
        CHECK_EQ(got.size(), 1u);
        CHECK(has(got, WSMFS_REV_EV_ALL, ""));
        got.clear();
        CHECK_EQ(macfsd_translate_events(srv, &ws, 2, paths, nullptr, nullptr, collect, &got), 1u);
        CHECK(has(got, WSMFS_REV_EV_ALL, ""));
    }
    got.clear();
    {   // a storm: coalesced into one EV_ALL
        std::vector<std::string> names;
        std::vector<const char*> paths;
        std::vector<uint32_t> evf(MACFSD_COALESCE_MAX + 1, 0);
        for (int i = 0; i <= MACFSD_COALESCE_MAX; i++) names.push_back(home + "/f" + std::to_string(i));
        for (auto& s : names) paths.push_back(s.c_str());
        CHECK_EQ(macfsd_translate_events(srv, &ws, paths.size(), paths.data(), evf.data(), nullptr, collect, &got), 1u);
        CHECK_EQ(got.size(), 1u);
        CHECK(has(got, WSMFS_REV_EV_ALL, ""));
        got.clear();
        paths.pop_back();   // exactly the limit: translated one by one
        CHECK_EQ(macfsd_translate_events(srv, &ws, paths.size(), paths.data(), evf.data(), nullptr, collect, &got),
                 (size_t)MACFSD_COALESCE_MAX * 2);
    }
    got.clear();
    {   // too long for an event: the deepest ancestor that fits, as SUBTREE
        std::string deep = home;
        while (deep.size() < WSMFS_REV_EV_PATH_MAX + 200) deep += "/abcdefghij";
        const char* paths[] = {deep.c_str()};
        uint32_t evf[] = {0};
        macfsd_translate_events(srv, &ws, 1, paths, evf, nullptr, collect, &got);
        CHECK_EQ(got.size(), 2u);
        for (auto& e : got) {
            CHECK_EQ(e.kind, (uint32_t)WSMFS_REV_EV_SUBTREE);
            CHECK(e.path.size() <= WSMFS_REV_EV_PATH_MAX);
            CHECK(e.path.back() != '/');
        }
    }
    got.clear();
    {   // the Data volume's own mount point also maps to the firmlinked path
        const char* paths[] = {"/System/Volumes/Data/Users/u/file"};
        uint32_t evf[] = {0};
        macfsd_translate_events(srv, &ws, 1, paths, evf, nullptr, collect, &got);
        CHECK(has(got, WSMFS_REV_EV_CHANGED, "Macintosh HD/System/Volumes/Data/Users/u/file"));
        CHECK(has(got, WSMFS_REV_EV_CHANGED, "Macintosh HD/Users/u/file"));
    }
    macfs_server_destroy(srv);
}

TEST_MAIN()
