// Guest payload, host side (src/wsm-runtime/src/guest_bundle.{hpp,cpp}): versions, sha256, index and
// manifest checks, the update decision, the install script, the /api/guest endpoints.
//
//   wsm_guest_bundle_tests [<repo root>]
// With a repo root on a POSIX system that has python3 and unzip, it also runs the real thing end to end:
// scripts/build-guest-bundle.py builds a bundle, Updater copies it into a fake guest home, and the
// generated install script runs the real wsmg with the tests/guest mocks (clang, launchctl, codesign).
#include "../src/wsm-runtime/src/guest_bundle.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "wsm/mini_json.hpp"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace wsm::runtime;
using namespace wsm::runtime::guestbundle;
namespace fs = std::filesystem;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}
static void spit(const fs::path& p, const std::string& d) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << d;
}

static const std::string H1 = std::string(64, 'a'), H2 = std::string(64, 'b');

static std::string index_json(const std::string& ver = "0.3.0", const std::string& minh = "0.2.6") {
    return "{\"version\":\"" + ver + "\",\"content_id\":\"" + H1 + "\",\"min_host_version\":\"" + minh +
           "\",\"zip\":\"wsm-guest-" + ver + ".zip\",\"zip_sha256\":\"" + H2 + "\",\"zip_size\":1234}";
}

static void unit_tests() {
    // sha256: FIPS 180-2 vectors, and the same digest whatever the chunking.
    CHECK(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(sha256_hex(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    {
        std::string data;
        for (int i = 0; i < 1000; ++i) data += static_cast<char>(i * 7);
        for (size_t step : {1u, 3u, 63u, 64u, 65u, 200u}) {
            Sha256 s;
            for (size_t i = 0; i < data.size(); i += step) s.update(data.data() + i, std::min(step, data.size() - i));
            CHECK(s.hex() == sha256_hex(data));
        }
    }
    CHECK(is_sha256_hex(H1) && !is_sha256_hex(std::string(64, 'A')) && !is_sha256_hex(std::string(63, 'a')));

    // Versions: the same order as wsmg's version_ge.
    CHECK(compare_versions("0.3.0", "0.2.6") == 1);
    CHECK(compare_versions("0.2.6", "0.2.6") == 0);
    CHECK(compare_versions("0.10.0", "0.9.9") == 1);
    CHECK(compare_versions("1.0.0-rc1", "1.0.0") == -1);
    CHECK(compare_versions("1.0.0", "1.0.0-rc1") == 1);
    CHECK(compare_versions("1.0.0-alpha", "1.0.0-beta") == -1);
    CHECK(!compare_versions("1.0", "1.0.0"));
    CHECK(!compare_versions("v1.0.0", "1.0.0"));
    CHECK(!compare_versions("1.0.0-", "1.0.0"));
    CHECK(!compare_versions("1.0.0-a b", "1.0.0"));
    CHECK(!compare_versions("1.0.0.0", "1.0.0"));
    CHECK(!compare_versions("1.x.0", "1.0.0"));

    // Index.
    Index idx;
    std::string err;
    CHECK(parse_index(index_json(), idx, &err) && idx.version == "0.3.0" && idx.zip_size == 1234);
    CHECK(!parse_index(index_json("0.3"), idx, &err));
    CHECK(!parse_index("{\"version\":\"0.3.0\"}", idx, &err));
    {
        std::string j = index_json();
        std::string bad = j; bad.replace(bad.find("wsm-guest-0.3.0.zip"), 19, "../../evil.zip.....");
        CHECK(!parse_index(bad, idx, &err));
        bad = j; bad.replace(bad.find("1234"), 4, "-1.5");
        CHECK(!parse_index(bad, idx, &err));
        bad = j; bad.replace(bad.find(H2), 64, std::string(64, 'g'));
        CHECK(!parse_index(bad, idx, &err));
    }
    CHECK(parse_index(index_json(), idx));

    // Manifest: built here the way build-guest-bundle.py writes it.
    std::vector<FileEntry> files = {{"shims/wsm-trim.sh", "755", sha256_hex("a"), 1}, {"wsmg", "755", sha256_hex("bb"), 2}};
    auto manifest = [&](const std::vector<FileEntry>& f, const std::string& cid) {
        std::string o = "{\n  \"schema\": 1,\n  \"name\": \"wsm-guest\",\n  \"version\": \"0.3.0\",\n  \"min_host_version\": \"0.2.6\",\n"
                        "  \"min_macos\": \"26.0\",\n  \"content_id\": \"" + cid + "\",\n  \"files\": [\n";
        for (size_t i = 0; i < f.size(); ++i)
            o += "    {\"path\": \"" + f[i].path + "\", \"mode\": \"" + f[i].mode + "\", \"size\": " + std::to_string(f[i].size) +
                 ", \"sha256\": \"" + f[i].sha256 + "\"}" + (i + 1 < f.size() ? "," : "") + "\n";
        return o + "  ]\n}\n";
    };
    Manifest m;
    // content_id definition: sha256 of "<sha> <mode> <path>\n", sorted.
    CHECK(content_id(files) == sha256_hex(files[0].sha256 + " 755 shims/wsm-trim.sh\n" + files[1].sha256 + " 755 wsmg\n"));
    CHECK(content_id({files[1], files[0]}) == content_id(files));
    CHECK(parse_manifest(manifest(files, content_id(files)), m, &err) && m.files.size() == 2 && m.version == "0.3.0");
    CHECK(!parse_manifest(manifest(files, H1), m, &err) && err.find("content_id") != std::string::npos);
    CHECK(!parse_manifest(manifest({files[1], files[0]}, content_id(files)), m, &err));          // not sorted
    for (const char* p : {"../x", "/etc/passwd", "a//b", "a/./b", "a b", "a\\\\b", "x/", "a/../b"}) {
        std::vector<FileEntry> f = {{p, "644", sha256_hex(""), 0}};
        CHECK(!parse_manifest(manifest(f, content_id(f)), m, &err));
    }
    {
        std::vector<FileEntry> f = {{"wsmg", "777", sha256_hex(""), 0}};
        CHECK(!parse_manifest(manifest(f, content_id(f)), m, &err));
        f = {{"guest-manifest.json", "644", sha256_hex(""), 0}};
        CHECK(!parse_manifest(manifest(f, content_id(f)), m, &err));
    }
    CHECK(safe_payload_path("src/wsm-guest-agent/common/wsm_b64.c") && !safe_payload_path(".."));

    // Guest status.
    GuestStatus g;
    CHECK(parse_status("{\"installed\":false}\n", g) && g.reachable && !g.installed);
    std::string st = "{\"installed\":true,\"version\":\"0.3.0\",\"content_id\":\"" + H1 +
                     "\",\"min_host_version\":\"0.2.6\",\"previous\":\"0.2.9\",\"built\":true,\"agents\":[\"apps\",\"companion\"]}";
    CHECK(parse_status("Warning: Permanently added ...\r\n" + st + "\r\n", g) && g.installed && g.version == "0.3.0" &&
          g.content_id == H1 && g.previous == "0.2.9" && g.built && g.agents.size() == 2);
    CHECK(!parse_status("sh: wsmg: not found\n", g));
    CHECK(!parse_status("{\"installed\":true,\"version\":\"x\",\"content_id\":\"" + H1 + "\"}", g));
    CHECK(status_command().find("status --json") != std::string::npos);

    // Decision.
    std::optional<Index> b = idx;
    GuestStatus none;                       // unreachable
    GuestStatus fresh; fresh.reachable = true;
    GuestStatus same; same.reachable = same.installed = true; same.version = "0.3.0"; same.content_id = H1;
    GuestStatus older = same; older.version = "0.2.9"; older.content_id = H2;
    GuestStatus newer = same; newer.version = "0.4.0"; newer.content_id = H2;
    GuestStatus dev = same; dev.content_id = H2;
    CHECK(decide(std::nullopt, fresh, "0.2.6", false).action == Action::NoBundle);
    CHECK(decide(b, fresh, "0.2.5", false).action == Action::HostTooOld);
    CHECK(decide(b, fresh, "garbage", false).action == Action::HostTooOld);
    CHECK(decide(b, none, "0.2.6", false).action == Action::GuestUnreachable);
    CHECK(decide(b, fresh, "0.2.6", false).action == Action::Install);
    CHECK(decide(b, same, "0.2.6", false).action == Action::None);
    CHECK(decide(b, same, "0.2.6", true).action == Action::Install);
    CHECK(decide(b, older, "0.2.6", false).action == Action::Install);
    CHECK(decide(b, newer, "0.2.6", false).action == Action::Install);
    CHECK(decide(b, dev, "0.2.6", false).action == Action::Install);
    CHECK(std::string(action_name(Action::HostTooOld)) == "host_too_old");

    // Install script.
    std::string sc = install_script(idx, "0.2.6", false);
    CHECK(sc.find("Library/Caches/WSM/inbox/wsm-guest-0.3.0.zip") != std::string::npos);
    CHECK(sc.find("--expect-content-id " + H1) != std::string::npos && sc.find("--host-version 0.2.6") != std::string::npos);
    CHECK(sc.find("ditto -x -k") != std::string::npos && sc.find(H2) != std::string::npos && sc.find("--force") == std::string::npos);
    CHECK(install_script(idx, "0.2.6", true).find(" --force") != std::string::npos);
    CHECK(install_script(idx, "0.2.6; rm -rf ~", false).empty());
    Index evil = idx; evil.version = "0.3.0$(reboot)";
    CHECK(install_script(evil, "0.2.6", false).empty());
    evil = idx; evil.content_id = "x;y";
    CHECK(install_script(evil, "0.2.6", false).empty());
    CHECK(inbox_rel(idx) == "Library/Caches/WSM/inbox/wsm-guest-0.3.0.zip");
}

// Updater with a fake guest: no shell, no ssh.
static void updater_tests(const fs::path& tmp) {
    fs::path dir = tmp / "host-guest";
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::string zipdata(777, 'z');
    std::string zsha = sha256_hex(zipdata);
    std::string idxj = "{\"version\":\"0.3.0\",\"content_id\":\"" + H1 + "\",\"min_host_version\":\"0.2.6\",\"zip\":\"wsm-guest-0.3.0.zip\","
                       "\"zip_sha256\":\"" + zsha + "\",\"zip_size\":777}";
    Updater u(dir.string(), "0.2.6");
    Io io;
    bool reachable = true, installed = false;
    std::string guest_cid = H2;
    int install_rc = 0;
    std::vector<std::string> copied, ran;
    io.exec = [&](const std::string& script, std::string* out) -> int {
        if (!reachable) return -1;
        ran.push_back(script);
        if (script.find("status --json") != std::string::npos) {
            *out = installed ? "{\"installed\":true,\"version\":\"0.3.0\",\"content_id\":\"" + guest_cid + "\",\"min_host_version\":\"0.2.6\",\"previous\":null,\"built\":true,\"agents\":[]}\n"
                             : "{\"installed\":false}\n";
            return 0;
        }
        *out = install_rc ? "wsmg: install: build failed; nothing changed\n" : "wsmg: installed 0.3.0\n";
        if (!install_rc) { installed = true; guest_cid = H1; }
        return install_rc;
    };
    io.copy = [&](const std::string& local, const std::string& rel) { copied.push_back(local + "|" + rel); return true; };
    mj::Value v;

    // No bundle on the host.
    auto r = u.handle_api("GET", "/api/guest/status", "", io);
    CHECK(r && r->status == 200 && mj::parse(r->json, v) && v.str("action") == "no_bundle");
    CHECK(u.handle_api("POST", "/api/guest/update", "", io)->status == 404);

    spit(dir / "wsm-guest.json", idxj);
    spit(dir / "wsm-guest-0.3.0.zip", zipdata);
    r = u.handle_api("GET", "/api/guest/status", "", io);
    CHECK(r && mj::parse(r->json, v) && v.str("action") == "install" && !v.get("guest")->boolean("installed", true));
    CHECK(v.get("bundle")->str("version") == "0.3.0" && v.str("host_version") == "0.2.6");

    // Install fails in the guest: 500 with wsmg's message.
    install_rc = 6;
    r = u.handle_api("POST", "/api/guest/update", "", io);
    CHECK(r && r->status == 500 && mj::parse(r->json, v) && v.get("last")->num("exit_code", 0) == 6);
    CHECK(v.get("last")->str("message").find("build failed") != std::string::npos);
    CHECK(copied.size() == 1 && copied[0].find("|Library/Caches/WSM/inbox/wsm-guest-0.3.0.zip") != std::string::npos);

    // Install works: the document shows the new state.
    install_rc = 0;
    r = u.handle_api("POST", "/api/guest/update", "{}", io);
    CHECK(r && r->status == 200 && mj::parse(r->json, v) && v.str("action") == "none" && v.get("guest")->str("version") == "0.3.0");
    CHECK(v.get("last")->boolean("ran", false) && v.get("last")->str("message") == "installed 0.3.0");

    // Up to date: no copy, no install.
    size_t nc = copied.size(), nr = ran.size();
    r = u.handle_api("POST", "/api/guest/update", "", io);
    CHECK(r && r->status == 200 && copied.size() == nc && ran.size() == nr + 1);
    r = u.handle_api("POST", "/api/guest/update", "{\"force\":true}", io);
    CHECK(r && r->status == 200 && copied.size() == nc + 1 && ran.size() >= 2 && ran[ran.size() - 2].find("--force") != std::string::npos);

    // Tampered zip: never copied.
    guest_cid = H2;
    spit(dir / "wsm-guest-0.3.0.zip", std::string(777, 'y'));
    nc = copied.size();
    r = u.handle_api("POST", "/api/guest/update", "", io);
    CHECK(r && r->status == 500 && copied.size() == nc && mj::parse(r->json, v) && v.get("last")->str("message").find("checksum") != std::string::npos);

    // Guest unreachable, wrong method, bad body, other paths.
    reachable = false;
    CHECK(u.handle_api("POST", "/api/guest/update", "", io)->status == 503);
    CHECK(u.handle_api("GET", "/api/guest/update", "", io)->status == 405);
    CHECK(u.handle_api("POST", "/api/guest/status", "", io)->status == 405);
    CHECK(u.handle_api("POST", "/api/guest/update", "nope", io)->status == 400);
    CHECK(!u.handle_api("GET", "/api/mac/apps", "", io));

    // Host too old for the bundle.
    reachable = true;
    Updater old(dir.string(), "0.2.5");
    CHECK(old.handle_api("POST", "/api/guest/update", "", io)->status == 409);
}

// AsyncUpdater: jobs on a worker, one at a time; the HTTP side only reads the cached document.
static void async_tests(const fs::path& tmp) {
    fs::path dir = tmp / "async-guest";
    fs::remove_all(dir);
    fs::create_directories(dir);
    std::string zipdata(500, 'q');
    spit(dir / "wsm-guest.json", "{\"version\":\"0.3.0\",\"content_id\":\"" + H1 + "\",\"min_host_version\":\"0.2.6\",\"zip\":\"wsm-guest-0.3.0.zip\","
                                 "\"zip_sha256\":\"" + sha256_hex(zipdata) + "\",\"zip_size\":500}");
    spit(dir / "wsm-guest-0.3.0.zip", zipdata);
    std::mutex m;
    std::condition_variable cv;
    bool gate_open = true, installed = false;
    int installs = 0;
    Io io;
    io.exec = [&](const std::string& script, std::string* out) -> int {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return gate_open; });
        if (script.find("status --json") != std::string::npos) {
            *out = installed ? "{\"installed\":true,\"version\":\"0.3.0\",\"content_id\":\"" + H1 + "\",\"built\":true,\"agents\":[]}\n" : "{\"installed\":false}\n";
            return 0;
        }
        ++installs;
        installed = true;
        *out = "wsmg: installed 0.3.0\n";
        return 0;
    };
    io.copy = [&](const std::string&, const std::string&) { return true; };
    mj::Value v;
    std::thread opener;
    {
        AsyncUpdater a(dir.string(), "0.2.6");
        CHECK(mj::parse(a.status_json(), v) && v.str("action") == "unknown" && !v.boolean("busy", true) && v.num("checked_ms", -1) == 0);
        // A check: no install.
        auto r = a.handle_api("POST", "/api/guest/check", "", io, 1000);
        CHECK(r && r->status == 202);
        a.wait();
        CHECK(mj::parse(a.status_json(), v) && v.str("action") == "install" && v.num("checked_ms", 0) == 1000 && installs == 0);
        // An update while another job runs: 409, and the first one finishes normally.
        { std::lock_guard<std::mutex> lk(m); gate_open = false; }
        CHECK(a.handle_api("POST", "/api/guest/update", "", io, 2000)->status == 202);
        CHECK(a.busy());
        CHECK(a.handle_api("POST", "/api/guest/update", "", io, 2001)->status == 409);
        CHECK(mj::parse(a.handle_api("GET", "/api/guest/status", "", io, 2002)->json, v) && v.boolean("busy", false));
        { std::lock_guard<std::mutex> lk(m); gate_open = true; }
        cv.notify_all();
        a.wait();
        CHECK(!a.busy() && installs == 1);
        CHECK(mj::parse(a.status_json(), v) && v.str("action") == "none" && v.get("guest")->str("version") == "0.3.0");
        CHECK(a.last_result() && a.last_result()->exit_code == 0);
        CHECK(a.handle_api("POST", "/api/guest/update", "{\"force\":true}", io, 3000)->status == 202);
        a.wait();
        CHECK(installs == 2);
        CHECK(a.handle_api("POST", "/api/guest/update", "[", io, 3001)->status == 400);
        CHECK(a.handle_api("GET", "/api/guest/update", "", io, 3002)->status == 405);
        CHECK(!a.handle_api("GET", "/api/mac/apps", "", io, 3003));
        // Destroyed while a job runs: the destructor waits for it.
        { std::lock_guard<std::mutex> lk(m); gate_open = false; }
        CHECK(a.start(io, AsyncUpdater::Job::Check, 4000));
        opener = std::thread([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            { std::lock_guard<std::mutex> lk(m); gate_open = true; }
            cv.notify_all();
        });
    }   // ~AsyncUpdater waits here until the opener lets the job finish
    opener.join();
    CHECK(mj::parse("{}", v));
}

#if !defined(_WIN32)
static int sh(const std::string& cmd) {
    int rc = std::system(cmd.c_str());
    return rc == -1 ? -1 : WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}
static std::string q(const std::string& s) {   // single-quote for sh
    std::string o = "'";
    for (char c : s) o += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return o + "'";
}

// The real builder, the real install script, the real wsmg (with mocks), in a fake guest home.
static void end_to_end(const fs::path& repo, const fs::path& tmp) {
    if (sh("command -v python3 >/dev/null 2>&1 && command -v unzip >/dev/null 2>&1") != 0) {
        std::cout << "end-to-end: skipped (needs python3 and unzip)\n";
        return;
    }
    fs::path T = tmp / "e2e";
    fs::remove_all(T);
    fs::path dist = T / "dist", home = T / "guest home", bin = T / "bin";
    fs::create_directories(home);
    fs::create_directories(bin);
    CHECK(sh("python3 -I " + q((repo / "scripts/build-guest-bundle.py").string()) + " --root " + q(repo.string()) + " --out " + q(dist.string()) + " >/dev/null") == 0);
    for (const char* m : {"tests/guest/mock-wsmg/clang", "tests/guest/mock-wsmg/launchctl", "tests/guest/mock-wsmg/zsh",
                          "tests/guest/mock/codesign", "tests/guest/mock/plutil"})
        fs::copy_file(repo / m, bin / fs::path(m).filename(), fs::copy_options::overwrite_existing);
    spit(bin / "ditto", "#!/bin/sh\n# mock: ditto -x -k <zip> <dir>\n[ \"$1\" = -x ] && [ \"$2\" = -k ] || exit 2\nexec unzip -q -o \"$3\" -d \"$4\"\n");
    sh("chmod +x " + q(bin.string()) + "/*");

    // The index and manifest the builder wrote check out here too.
    Index idx;
    std::string err;
    CHECK(parse_index(slurp(dist / "wsm-guest.json"), idx, &err));
    CHECK(verify_zip((dist / idx.zip).string(), idx).empty());
    fs::path un = T / "unpacked";
    CHECK(sh("unzip -q " + q((dist / idx.zip).string()) + " -d " + q(un.string())) == 0);
    Manifest m;
    fs::path payload = un / ("wsm-guest-" + idx.version);
    CHECK(parse_manifest(slurp(payload / "guest-manifest.json"), m, &err));
    if (!err.empty()) std::cerr << "manifest: " << err << "\n";
    CHECK(m.content_id == idx.content_id && m.version == idx.version);
    CHECK(verify_payload_dir(payload.string(), m).empty());
    spit(payload / "wsmg", slurp(payload / "wsmg") + "#");
    auto bad = verify_payload_dir(payload.string(), m);
    CHECK(bad.size() == 1 && bad[0] == "wsmg");

    Io io;
    io.copy = [&](const std::string& local, const std::string& rel) {
        std::error_code ec;
        fs::create_directories((home / rel).parent_path(), ec);
        return fs::copy_file(local, home / rel, fs::copy_options::overwrite_existing, ec);
    };
    int n = 0;
    io.exec = [&](const std::string& script, std::string* out) -> int {
        fs::path sf = T / ("script" + std::to_string(++n) + ".sh"), of = T / ("out" + std::to_string(n));
        spit(sf, script);
        int rc = sh("env HOME=" + q(home.string()) + " PATH=" + q(bin.string()) + ":\"$PATH\" MOCK_LOG=" + q((T / "mock.log").string()) +
                    " MOCK_LAUNCHD=" + q((T / "launchd").string()) + " /bin/sh " + q(sf.string()) + " >" + q(of.string()) + " 2>&1");
        *out = slurp(of);
        return rc;
    };
    Updater u(dist.string(), "0.2.6");
    Plan p;
    GuestStatus g;
    Result r = u.update(io, false, &p, &g);
    CHECK(p.action == Action::Install && r.ran && r.exit_code == 0);
    if (r.exit_code != 0) std::cerr << "install output: " << r.message << "\n" << slurp(T / ("out" + std::to_string(n)));
    CHECK(!fs::exists(home / inbox_rel(idx)));                           // the zip is cleaned up
    g = u.query(io);
    CHECK(g.installed && g.content_id == idx.content_id && g.version == idx.version);
    r = u.update(io, false, &p, &g);
    CHECK(p.action == Action::None && !r.ran);
    // A corrupted copy in transit is refused by the script itself.
    io.copy = [&](const std::string&, const std::string& rel) { spit(home / rel, "not the zip"); return true; };
    r = u.update(io, true, &p, &g);
    CHECK(r.ran && r.exit_code == 3 && r.message.find("checksum") != std::string::npos);
    CHECK(!fs::exists(home / inbox_rel(idx)));
    std::cout << "end-to-end: ok\n";
}
#endif

int main(int argc, char** argv) {
    unit_tests();
    fs::path tmp = fs::temp_directory_path() / ("wsm_guest_bundle_tests." + std::to_string(
#if defined(_WIN32)
        0
#else
        static_cast<long>(getpid())
#endif
        ));
    fs::create_directories(tmp);
    updater_tests(tmp);
    async_tests(tmp);
#if !defined(_WIN32)
    if (argc > 1) end_to_end(fs::path(argv[1]), tmp);
#else
    (void)argc; (void)argv;
#endif
    std::error_code ec;
    fs::remove_all(tmp, ec);
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_guest_bundle_tests: ok\n";
    return 0;
}
