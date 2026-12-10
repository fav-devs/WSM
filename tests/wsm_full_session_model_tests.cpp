// The full-session account's menu (docs/wsm-menu.md), host side: the request the Mac writes, how the host
// reads it, and the command that installs the menu. Pure parts everywhere; the generated shell runs too
// on Linux/macOS (sh tests/run-host-model-tests.sh). The controller's use of them is in
// wsm_full_session_tests (Windows only).
#include "wsm/full_session.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#ifndef _WIN32
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace wsm::runtime::fullsession;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

static void test_parse() {
    CHECK(parse_session_request("stop\n") == SessionRequest::Stop);
    CHECK(parse_session_request("  stop \r\n") == SessionRequest::Stop);
    CHECK(parse_session_request("stop") == SessionRequest::Stop);
    CHECK(parse_session_request("") == SessionRequest::None);
    CHECK(parse_session_request("\n") == SessionRequest::None);
    CHECK(parse_session_request("stopx") == SessionRequest::None);
    CHECK(parse_session_request("STOP") == SessionRequest::None);
    CHECK(parse_session_request("start") == SessionRequest::None);
    CHECK(parse_session_request("stop\nrm -rf /") == SessionRequest::None);
    CHECK(parse_session_request(std::string(200, 'x') + "stop") == SessionRequest::None);
    CHECK(std::string(kSessionRequestPath) == "/Users/Shared/WSM/session-request");   // WSMCompanion.m kSessionRequest
}

static void test_commands_text() {
    const std::string r = session_request_command();
    CHECK(r.find("f='/Users/Shared/WSM/session-request'") != std::string::npos);
    CHECK(r.find("head -c 64") != std::string::npos);
    CHECK(r.find("-L") != std::string::npos);                        // a link is never read
    const std::string m = session_menu_install_command();
    CHECK(m.find("session-menu install") != std::string::npos && m.find("grep -qx session-menu") != std::string::npos);
    CHECK(m.find("exit 3") != std::string::npos);
    CHECK(session_request_command("/tmp/a b'c").find("f='/tmp/a b'\\''c'") != std::string::npos);
}

#ifndef _WIN32
static std::string g_tmp;

static int run_sh(const std::string& script, std::string& out, const std::string& home = "") {
    const std::string sf = g_tmp + "/script.sh", of = g_tmp + "/out.txt";
    { std::ofstream(sf) << script; }
    std::string cmd = (home.empty() ? std::string() : "HOME='" + home + "' ") + "/bin/sh '" + sf + "' >'" + of + "' 2>/dev/null";
    const int st = std::system(cmd.c_str());
    std::ifstream f(of); std::stringstream ss; ss << f.rdbuf(); out = ss.str();
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static bool exists(const std::string& p) { struct stat s; return lstat(p.c_str(), &s) == 0; }
static void write(const std::string& p, const std::string& body) { std::ofstream(p) << body; }

static void test_request_shell() {
    const std::string dir = g_tmp + "/Shared WSM's";              // a space and a quote, on purpose
    mkdir(dir.c_str(), 0777);
    const std::string req = dir + "/session-request";
    std::string out;
    CHECK(run_sh(session_request_command(req), out) == 0 && out.empty());   // nothing asked

    write(req, "stop\n");
    CHECK(run_sh(session_request_command(req), out) == 0 && parse_session_request(out) == SessionRequest::Stop);
    CHECK(!exists(req));                                            // taken once
    CHECK(run_sh(session_request_command(req), out) == 0 && out.empty());

    write(req, std::string(5000, 'y'));                              // too long: cut, not acted on
    CHECK(run_sh(session_request_command(req), out) == 0 && out.size() <= kSessionRequestMax);
    CHECK(parse_session_request(out) == SessionRequest::None && !exists(req));

    const std::string secret = g_tmp + "/secret.txt";
    write(secret, "stop\n");
    CHECK(symlink(secret.c_str(), req.c_str()) == 0);               // a link: removed unread, its target kept
    CHECK(run_sh(session_request_command(req), out) == 0 && out.empty() && !exists(req) && exists(secret));

    mkdir(req.c_str(), 0777);                                       // not a file: removed
    CHECK(run_sh(session_request_command(req), out) == 0 && out.empty() && !exists(req));
}

static void test_menu_install_shell() {
    const std::string home = g_tmp + "/home";
    mkdir(home.c_str(), 0755);
    mkdir((home + "/bin").c_str(), 0755);
    const std::string req = g_tmp + "/req";
    std::string out;
    write(req, "stop\n");                                            // left over from an earlier session
    CHECK(run_sh(session_menu_install_command(req), out, home) == 3 && !exists(req));   // no wsmg

    const std::string w = home + "/bin/wsmg", log = g_tmp + "/wsmg.log";
    write(w, "#!/bin/sh\ncase \"$1\" in commands) printf 'install\\nsettings\\n' ;; *) echo \"$*\" >> '" + log + "' ;; esac\n");
    chmod(w.c_str(), 0755);
    CHECK(run_sh(session_menu_install_command(req), out, home) == 3 && !exists(log));    // an older wsmg

    write(w, "#!/bin/sh\ncase \"$1\" in commands) printf 'install\\nsession-menu\\nsettings\\n' ;; *) echo \"$*\" >> '" + log +
             "'; exit \"${WSMG_RC:-0}\" ;; esac\n");
    write(req, "stop\n");
    CHECK(run_sh(session_menu_install_command(req), out, home) == 0 && !exists(req));
    std::string l; { std::ifstream f(log); std::getline(f, l); }
    CHECK(l == "session-menu install");
    CHECK(run_sh("WSMG_RC=5; export WSMG_RC\n" + session_menu_install_command(req), out, home) == 5);   // no sudo: passed on
}
#endif

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    test_parse();
    test_commands_text();
#ifndef _WIN32
    const char* base = std::getenv("TMPDIR");
    std::string buf = std::string(base && *base ? base : "/tmp") + "/wsm-fsm.XXXXXX";
    if (!mkdtemp(buf.data())) { std::printf("no temp dir\n"); return 1; }
    g_tmp = buf;
    test_request_shell();
    test_menu_install_shell();
    if (std::system(("rm -rf '" + g_tmp + "'").c_str()) != 0) std::printf("note: could not remove %s\n", g_tmp.c_str());
#endif
    if (g_fail) { std::printf("wsm_full_session_model_tests: %d check(s) failed\n", g_fail); return 1; }
    std::printf("wsm_full_session_model_tests: all passed\n");
    return 0;
}
