// `wsm dev`'s two halves against each other: the C++ requests and reply parser (wsm/dev_loop.hpp) talking to the real
// Mac helper (src/wsm-guest/dev/wsm-dev.mjs), started the way wsm.exe starts it over ssh (`wsmg dev session`, here the
// checkout's wsmg), over pipes. POSIX and Node 22+; skipped (exit 0) without node. Args: <repo root>
// (tests/run-host-model-tests.sh passes it).
#include "wsm/dev_loop.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <vector>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace wsm::runtime;
using namespace wsm::runtime::devloop;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string read_file(const std::string& p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }
static void sh(const std::string& c) { if (std::system(c.c_str()) != 0) std::cerr << "command failed: " << c << "\n"; }
static bool exists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }

int main(int argc, char** argv) {
    const std::string root = argc > 1 ? argv[1] : ".";
    if (std::system("node -e 'process.exit(+process.versions.node.split(\".\")[0] >= 22 ? 0 : 1)' >/dev/null 2>&1") != 0) {
        std::cout << "wsm_dev_protocol_tests: skipped (no Node.js 22+)\n";
        return 0;
    }
    const char* tmp_env = std::getenv("TMPDIR");
    std::string base = std::string(tmp_env && *tmp_env ? tmp_env : "/tmp") + "/wsm-dev-proto.XXXXXX";
    std::vector<char> b(base.begin(), base.end()); b.push_back(0);
    const char* dir = mkdtemp(b.data());
    if (!dir) { std::cerr << "mkdtemp failed\n"; return 1; }
    const std::string home = dir, proj = home + "/build/app";
    sh(("mkdir -p '" + proj + "/node_modules' && printf old > '" + proj + "/stale.js' && printf keep > '" + proj + "/node_modules/k.js'"));

    int to_child[2], from_child[2];
    if (pipe(to_child) || pipe(from_child)) return 1;
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(to_child[0], 0); dup2(from_child[1], 1);
        close(to_child[1]); close(from_child[0]);
        setenv("HOME", home.c_str(), 1);
        const std::string wsmg = root + "/src/wsm-guest/wsmg/wsmg";
        execlp("sh", "sh", wsmg.c_str(), "dev", "session", "--name", "app", static_cast<char*>(nullptr));
        _exit(127);
    }
    close(to_child[0]); close(from_child[1]);
    FILE* in = fdopen(from_child[0], "r");
    auto send = [&](const std::string& s) { size_t off = 0; while (off < s.size()) { const ssize_t n = write(to_child[1], s.data() + off, s.size() - off); if (n <= 0) break; off += static_cast<size_t>(n); } };
    auto line = [&]() { std::string l; int ch; while ((ch = fgetc(in)) != EOF && ch != '\n') l += static_cast<char>(ch); return l; };

    // The rules, then a listing of two files: the Mac copy needs both, and only it has stale.js.
    for (const auto& r : default_rules()) send(rule_line(r));
    const std::string body = "export default function App() { return null; }\n";
    const std::string unicode_rel = "src/caf\xc3\xa9 file.js";
    send(listing({{"App.js", body.size(), 1700000000000}, {unicode_rel, 3, 1700000000000}}));
    bool in_list = false;
    int64_t left = 0;
    std::vector<std::string> need, stale;
    char kind = 0;
    for (int lists = 0; lists < 2;) {
        const Reply r = parse_reply(line(), in_list);
        if (r.kind == 'N' || r.kind == 'X') { kind = r.kind; left = r.id; in_list = left > 0; if (!in_list) ++lists; continue; }
        CHECK(r.kind == 'P');
        (kind == 'N' ? need : stale).push_back(r.text);
        if (--left == 0) { in_list = false; ++lists; }
    }
    CHECK(need.size() == 2 && need[0] == "App.js" && need[1] == unicode_rel);
    CHECK(stale.size() == 1 && stale[0] == "stale.js");

    // The files, a delete, a refused path, then a sync point.
    send(write_header(body.size(), 1700000000000, "App.js") + body);
    send(write_header(3, 1700000000000, unicode_rel) + "abc");
    send(write_header(1, 1, "node_modules/x.js") + "x");
    send(delete_line("stale.js"));
    send(sync_line(5));
    Reply s;
    std::string refused;
    for (int i = 0; i < 10; ++i) {
        const Reply r = parse_reply(line(), false);
        if (r.kind == 'E') refused = r.text;
        if (r.kind == 'S') { s = r; break; }
    }
    CHECK(refused == "refused node_modules/x.js");
    CHECK(s.kind == 'S' && s.id == 5 && s.files == 3 && s.bytes == static_cast<int64_t>(body.size() + 3));
    CHECK(read_file(proj + "/App.js") == body);
    CHECK(read_file(proj + "/" + unicode_rel) == "abc");
    CHECK(!exists(proj + "/stale.js"));
    CHECK(!exists(proj + "/node_modules/x.js") && exists(proj + "/node_modules/k.js"));

    // Control: ping, and a probe (no eas.json, so a profile error; no xcrun, so no simulator).
    send(control_line(1, "ping", ""));
    send(control_line(2, "probe", "{}"));
    std::map<int64_t, std::string> answers;
    while (answers.size() < 2) {
        const Reply r = parse_reply(line(), false);
        if (r.kind == 'R') answers[r.id] = r.text;
        else if (r.kind == '?' && r.text.empty() && feof(in)) break;
    }
    mj::Value v;
    CHECK(mj::parse(answers[1], v) && v.boolean("ok", false) && static_cast<int>(v.num("version", 0)) == kHelperVersion);
    const Probe p = parse_probe(answers[2]);
    CHECK(p.ok && p.exists && p.package_json == false && p.dir == proj);
    CHECK(plan_install(p, false).step == InstallStep::Fail && plan_install(p, false).why == proj + " has no package.json");

    close(to_child[1]);
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    fclose(in);
    sh("rm -rf '" + home + "'");
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_dev_protocol_tests: ok\n";
    return 0;
}
