// `wsm` / `wsm exec` / `wsm path` (src/wsm-runtime/include/wsm/mac_shell.hpp): quoting, the folder and path
// mapping, WSMENV, the remote command (run for real through /bin/sh where there is one), ssh's arguments,
// the status answer, the Windows Terminal fragment and the UTF-8 cleaner. Pure: runs anywhere.
#include "wsm/mac_shell.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
using namespace wsm::runtime;
using namespace wsm::runtime::macshell;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

#if !defined(_WIN32)
// Runs `remote` the way sshd would (the login shell's -c), with HOME and SHELL set; returns stdout+stderr.
static std::string run_sh(const std::string& home, const std::string& remote, int* rc = nullptr) {
    const std::string script = home + "/cmd.sh";
    { std::ofstream f(script, std::ios::binary); f << remote; }
    const std::string cmd = "cd / && HOME=" + sh_quote(home) + " SHELL=/bin/sh /bin/sh " + sh_quote(script) + " 2>&1";
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
        const int st = pclose(p);
        if (rc) *rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }
    return out;
}
#endif

int main() {
    // Quoting for the Mac's shell.
    {
        CHECK(sh_quote("") == "''");
        CHECK(sh_quote("it's") == "'it'\\''s'");
        CHECK(sh_word("make") == "make");
        CHECK(sh_word("a b") == "'a b'");
        CHECK(sh_word("$HOME") == "'$HOME'");
        CHECK(sh_word("") == "''");
        CHECK(join_args({"git", "commit", "-m", "it's \"done\""}) == "git commit -m 'it'\\''s \"done\"'");
        CHECK(join_args({}) == "");
    }
    // Quoting for a Windows command line (CommandLineToArgvW's rules).
    {
        CHECK(win_quote("ssh") == "ssh");
        CHECK(win_quote("") == "\"\"");
        CHECK(win_quote("a b") == "\"a b\"");
        CHECK(win_quote("a\"b") == "\"a\\\"b\"");
        CHECK(win_quote("C:\\Program Files\\WSM\\") == "\"C:\\Program Files\\WSM\\\\\"");
        CHECK(win_quote("a\\\\\"b") == "\"a\\\\\\\\\\\"b\"");
        CHECK(win_quote("C:\\x\\y") == "C:\\x\\y");   // backslashes alone need nothing
        CHECK(win_command_line({"ssh", "-p", "2222", "echo 'a b'"}) == "ssh -p 2222 \"echo 'a b'\"");
    }
    // Windows folders -> the Mac.
    {
        CHECK(home_relative_dir("C:\\src\\app") == "Windows/C/src/app");
        CHECK(home_relative_dir("c:/src//app/") == "Windows/C/src/app");
        CHECK(home_relative_dir("D:\\") == "Windows/D");
        CHECK(home_relative_dir("D:") == "Windows/D");
        CHECK(home_relative_dir("\\\\?\\C:\\a\\.\\b") == "Windows/C/a/b");
        CHECK(home_relative_dir("C:\\My Files\\it's") == "Windows/C/My Files/it's");
        CHECK(home_relative_dir("C:\\a\\..\\Windows").empty());
        CHECK(home_relative_dir("\\\\server\\share\\x").empty());
        CHECK(home_relative_dir("relative\\x").empty());
        CHECK(home_relative_dir("C:\\a\nb").empty());
        CHECK(home_relative_dir("").empty());
        CHECK(to_mac_path("C:\\Users\\bob\\file.txt", "wsm") == "/Users/wsm/Windows/C/Users/bob/file.txt");
        CHECK(to_mac_path("\\\\nas\\x", "wsm").empty());
        std::string w;
        CHECK(to_windows_path("/Users/wsm/Windows/C/Users/bob/file.txt", "wsm", w) && w == "C:\\Users\\bob\\file.txt");
        CHECK(to_windows_path("~/Windows/D/x", "wsm", w) && w == "D:\\x");
        CHECK(to_windows_path("/Users/wsm/Windows/E", "wsm", w) && w == "E:\\");
        CHECK(!to_windows_path("/Users/wsm/Documents", "wsm", w));
        CHECK(!to_windows_path("/Users/wsm/Windows/C/a:b", "wsm", w));
        CHECK(!to_windows_path("/tmp", "wsm", w));
    }
    // WSMENV.
    {
        std::map<std::string, std::string> env = {{"TOKEN", "s3cret 'x'"}, {"GOPATH", "C:\\go"}, {"PATHS", "C:\\a;\\\\nas\\b;;D:\\c"},
                                                  {"PLAIN", "C:\\not\\translated"}};
        auto get = [&](const std::string& n) -> std::optional<std::string> {
            auto it = env.find(n);
            return it == env.end() ? std::nullopt : std::optional<std::string>(it->second);
        };
        auto v = wsmenv("TOKEN:GOPATH/p:PATHS/l:PLAIN:MISSING:bad-name:1X::TOKEN", get, "wsm");
        CHECK(v.size() == 4);
        if (v.size() == 4) {
            CHECK(v[0].name == "TOKEN" && v[0].value == "s3cret 'x'");
            CHECK(v[1].name == "GOPATH" && v[1].value == "/Users/wsm/Windows/C/go");
            CHECK(v[2].name == "PATHS" && v[2].value == "/Users/wsm/Windows/C/a:\\\\nas\\b:/Users/wsm/Windows/D/c");
            CHECK(v[3].name == "PLAIN" && v[3].value == "C:\\not\\translated");
        }
        CHECK(wsmenv("", get, "wsm").empty());
        CHECK(env_name_ok("_A1") && !env_name_ok("A-B") && !env_name_ok("9") && !env_name_ok(""));
    }
    // The remote command's shape.
    {
        Request r;
        r.shell = true;
        r.win_cwd = "C:\\src";
        const std::string s = remote_command(r);
        CHECK(s.find("cd \"$HOME\"/'Windows/C/src' 2>/dev/null || {") == 0);
        CHECK(s.size() > 28 && s.substr(s.size() - 28) == "exec \"${SHELL:-/bin/zsh}\" -l");
        r.home = true;
        CHECK(remote_command(r) == "exec \"${SHELL:-/bin/zsh}\" -l");
        Request e;
        e.argv = {"ls", "-la", "my dir"};
        e.home = true;
        CHECK(remote_command(e) == "exec \"${SHELL:-/bin/zsh}\" -lc 'ls -la '\\''my dir'\\'''");
        e.script = "a | b";
        CHECK(remote_command(e) == "exec \"${SHELL:-/bin/zsh}\" -lc 'a | b'");
        e.home = false;
        e.cd = "~/proj";
        e.env = {{"A", "1 2"}, {"bad name", "x"}};
        CHECK(remote_command(e) == "cd \"$HOME\"/'proj' || exit 1; export A='1 2'; exec \"${SHELL:-/bin/zsh}\" -lc 'a | b'");
        e.cd = "/opt/x";
        e.env.clear();
        CHECK(remote_command(e).find("cd -- '/opt/x' || exit 1; ") == 0);
    }
#if !defined(_WIN32)
    // ... and what it does, through a real /bin/sh with a fake Mac home.
    if (access("/bin/sh", X_OK) == 0) {
        char tmpl[] = "/tmp/wsm-shell-XXXXXX";
        const char* tmpdir = std::getenv("TMPDIR");
        std::string base = tmpdir && *tmpdir ? std::string(tmpdir) + "/wsm-shell-XXXXXX" : std::string(tmpl);
        std::vector<char> buf(base.begin(), base.end());
        buf.push_back('\0');
        if (mkdtemp(buf.data())) {
            const std::string home = buf.data();
            mkdir((home + "/Windows").c_str(), 0755);
            mkdir((home + "/Windows/C").c_str(), 0755);
            mkdir((home + "/Windows/C/My src").c_str(), 0755);
            mkdir((home + "/Windows/C/My src/it's").c_str(), 0755);

            Request r;
            r.win_cwd = "C:\\My src\\it's";
            r.argv = {"sh", "-c", "pwd; printf '<%s>' \"$@\"; echo; echo \"$A\"", "x", "a b", "$HOME", "", "q'uote"};
            r.env = {{"A", "x'y $z"}};
            int rc = -1;
            std::string out = run_sh(home, remote_command(r), &rc);
            CHECK(rc == 0);
            CHECK(out == home + "/Windows/C/My src/it's\n<a b><$HOME><><q'uote>\nx'y $z\n");

            // Not shared: a note on stderr, then the home folder.
            r.win_cwd = "D:\\elsewhere";
            r.argv = {"pwd"};
            r.env.clear();
            out = run_sh(home, remote_command(r), &rc);
            CHECK(rc == 0);
            CHECK(out == "wsm: D:\\elsewhere is not on a drive shared with the Mac; starting in ~\n" + home + "\n");
            r.win_cwd = "\\\\nas\\share";
            out = run_sh(home, remote_command(r), &rc);
            CHECK(rc == 0 && out == "wsm: \\\\nas\\share is not on a drive shared with the Mac; starting in ~\n" + home + "\n");

            // A script line and the remote exit code.
            Request e;
            e.home = true;
            e.script = "echo one | tr a-z A-Z; exit 7";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 7 && out == "ONE\n");

            // --cd to a Mac folder that isn't there refuses to run.
            e.home = false;
            e.cd = "~/nope";
            e.script = "echo ran";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 1 && out.find("ran") == std::string::npos);
            e.cd = "~";
            e.script = "pwd";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 0 && out == home + "\n");
            e.cd = "C:\\My src";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 0 && out == home + "/Windows/C/My src\n");
            e.cd = "\\\\nas\\x";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 1 && out == "wsm: \\\\nas\\x is not on a drive shared with the Mac\n");
            e.cd = "C:\\missing";
            out = run_sh(home, remote_command(e), &rc);
            CHECK(rc == 1 && out == "wsm: C:\\missing is not on a drive shared with the Mac\n");

            std::string rmcmd = "rm -rf " + sh_quote(home);
            CHECK(std::system(rmcmd.c_str()) == 0);
        } else {
            CHECK(!"mkdtemp");
        }
    }
#endif
    // ssh's arguments.
    {
        Target t;
        t.port = 2299;
        t.key = "C:\\WSM\\runtime\\config\\guest\\id_ed25519";
        t.known_hosts = "C:\\WSM\\runtime\\config\\guest\\known_hosts";
        auto a = ssh_args(t, false, true, "exec x");
        CHECK(a.size() >= 6 && a[0] == "-i" && a[1] == "C:/WSM/runtime/config/guest/id_ed25519" && a[2] == "-p" && a[3] == "2299");
        CHECK(a.back() == "exec x" && a[a.size() - 2] == "wsm@127.0.0.1" && a[a.size() - 3] == "-T");
        auto has = [&](const std::vector<std::string>& v, const std::string& o) {
            for (size_t i = 0; i + 1 < v.size(); ++i) if (v[i] == "-o" && v[i + 1] == o) return true;
            return false;
        };
        CHECK(has(a, "BatchMode=yes"));
        CHECK(has(a, "IdentitiesOnly=yes"));
        CHECK(has(a, "StrictHostKeyChecking=accept-new"));
        CHECK(has(a, "UserKnownHostsFile=\"C:/WSM/runtime/config/guest/known_hosts\""));
        CHECK(has(a, "ConnectTimeout=10"));
        auto b = ssh_args(t, true, false, "exec y", 3);
        CHECK(!has(b, "BatchMode=yes") && has(b, "ConnectTimeout=3") && b[b.size() - 3] == "-tt");
        const std::string line = win_command_line(b);
        CHECK(line.find("\"UserKnownHostsFile=\\\"C:/WSM/runtime/config/guest/known_hosts\\\"\"") != std::string::npos);
    }
    // GET /api/vm/status.
    {
        auto s = parse_status("{\"state\":\"ready\",\"guest_connected\":true,\"pid\":42,\"uptime_ms\":600000,\"vcpus\":6,\"ram_mb\":8192,\"working_set_mb\":3000}");
        CHECK(s.ok && ready(s) && s.pid == 42 && s.vcpus == 6 && s.ram_mb == 8192);
        std::string why;
        CHECK(next_step(s, why) == Step::Ready);
        CHECK(status_text(s) == "macOS: Running\nSize:  6 CPUs, 8 GB\nUp:    10 min");
        const std::string j = status_json(s, 2222);
        mj::Value v;
        CHECK(mj::parse(j, v) && v.str("state") == "ready" && v.boolean("ready", false) && v.num("ssh_port", 0) == 2222);
        CHECK(v.get("watchdog") && v.get("watchdog")->t == mj::Value::T::Null);   // no report from the Mac yet
        {
            // the Mac's watchdog (docs/guest-watchdog.md): one more line in `wsm status`, an object in --json
            auto w = parse_status("{\"state\":\"ready\",\"guest_connected\":true,\"vcpus\":8,\"ram_mb\":16384,\"watchdog\":"
                                  "{\"level\":\"alert\",\"summary\":\"crash loop: com.apple.bluetoothd restarted 20 times in 10 min\","
                                  "\"age_ms\":65000,\"stale\":false}}");
            CHECK(w.watchdog_level == "alert" && w.watchdog_age_ms == 65000);
            CHECK(status_text(w) == "macOS: Running\nSize:  8 CPUs, 16 GB\nMac:   ALERT crash loop: com.apple.bluetoothd restarted 20 times in 10 min");
            mj::Value wv;
            CHECK(mj::parse(status_json(w, 2222), wv) && wv.get("watchdog") && wv.get("watchdog")->str("level") == "alert" &&
                  wv.get("watchdog")->num("age_s", 0) == 65 && !wv.get("watchdog")->boolean("stale", true));
            auto ok = parse_status("{\"state\":\"ready\",\"guest_connected\":true,\"watchdog\":{\"level\":\"ok\",\"summary\":\"ok: load 1.2 on 8 CPUs\","
                                   "\"age_ms\":3600000,\"stale\":true}}");
            CHECK(status_text(ok) == "macOS: Running\nMac:   ok: load 1.2 on 8 CPUs (60 min old)");
            CHECK(parse_status("{\"state\":\"ready\",\"watchdog\":null}").watchdog_age_ms == -1);
        }
        s.guest_connected = false;
        CHECK(!ready(s) && next_step(s, why) == Step::Wait);
        CHECK(status_text(s).rfind("macOS: Starting (waiting for macOS)", 0) == 0);
        CHECK(next_step(parse_status("{\"state\":\"paused\"}"), why) == Step::Start);
        CHECK(next_step(parse_status("{\"state\":\"stopped\"}"), why) == Step::Start);
        CHECK(next_step(parse_status("{\"state\":\"starting\"}"), why) == Step::Wait);
        CHECK(next_step(parse_status("{\"state\":\"not_installed\"}"), why) == Step::Fail && !why.empty());
        CHECK(next_step(parse_status("{\"state\":\"setup_attention\"}"), why) == Step::Fail && !why.empty());
        CHECK(next_step(parse_status("nope"), why) == Step::Fail);
        CHECK(next_step(parse_status("{}"), why) == Step::Fail);
        CHECK(next_step(parse_status("[1]"), why) == Step::Fail);
    }
    // The Windows Terminal profile.
    {
        const std::string f = terminal_fragment("C:\\Program Files\\WSM\\wsm.exe", "C:\\Program Files\\WSM\\wsm.ico");
        mj::Value v;
        CHECK(mj::parse(f, v) && v.is_obj());
        const mj::Value* profiles = v.get("profiles");
        CHECK(profiles && profiles->is_arr() && profiles->a.size() == 1);
        if (profiles && profiles->is_arr() && profiles->a.size() == 1) {
            const mj::Value& p = profiles->a[0];
            CHECK(p.str("guid") == kTerminalProfileGuid);
            CHECK(p.str("name") == "macOS");
            CHECK(p.str("commandline") == "\"C:\\Program Files\\WSM\\wsm.exe\" shell --home");
            CHECK(p.str("icon") == "C:\\Program Files\\WSM\\wsm.ico");
        }
        mj::Value w;
        CHECK(mj::parse(terminal_fragment("C:\\wsm.exe", ""), w) && w.get("profiles") && !w.get("profiles")->a[0].get("icon") &&
              w.get("profiles")->a[0].str("commandline") == "C:\\wsm.exe shell --home");
    }
    // UTF-8 for JSON.
    {
        CHECK(utf8_clean("plain") == "plain");
        CHECK(utf8_clean("caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x8D\x8E") == "caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x8D\x8E");
        CHECK(utf8_clean("a\xFF" "b") == "a\xEF\xBF\xBD" "b");
        CHECK(utf8_clean("\xC0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD");             // overlong
        CHECK(utf8_clean("\xED\xA0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");   // a surrogate
        CHECK(utf8_clean("\xE2\x82") == "\xEF\xBF\xBD\xEF\xBF\xBD");             // cut short
        CHECK(utf8_clean("\xF4\x90\x80\x80").find("\xEF\xBF\xBD") == 0);          // past U+10FFFF
        CHECK(valid_utf8("ok \xC3\xA9") && !valid_utf8("\x80"));
        CHECK(utf8_clean(std::string("a\0b", 3)) == std::string("a\0b", 3));
    }

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "mac shell tests passed\n";
    return 0;
}
