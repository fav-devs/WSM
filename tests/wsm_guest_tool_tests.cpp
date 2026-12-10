// Host calls to guest scripts: wsmg first, the copied script as fallback (wsm/guest_tool.hpp). Pure.
// On POSIX the generated commands also run under /bin/sh against a fake $HOME.
#include "wsm/guest_tool.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

using namespace wsm::runtime::guesttool;

#if !defined(_WIN32)
static int sh(const std::string& home, const std::string& cmd, std::string* out) {
    const std::string full = "HOME='" + home + "' /bin/sh -c '" + [&] {
        std::string q;
        for (char c : cmd) { if (c == '\'') q += "'\\''"; else q += c; }
        return q;
    }() + "' 2>/dev/null";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return -1;
    char buf[256];
    out->clear();
    while (fgets(buf, sizeof buf, p)) *out += buf;
    const int st = pclose(p);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
#endif

int main(int argc, char** argv) {
    {
        Call c = make_call(true, kShrink, "C:\\WSM", "--leftovers-only", "taskpolicy -b ");
        CHECK(!c.copy && c.local_path.empty());
        CHECK(c.command == "[ -x \"$HOME/bin/wsmg\" ] || exit 199; taskpolicy -b \"$HOME/bin/wsmg\" shrink --leftovers-only");
        c = make_call(false, kShrink, "C:\\WSM", "--leftovers-only", "taskpolicy -b ");
        CHECK(c.copy && c.local_path == "C:\\WSM\\src\\wsm-guest\\agent\\wsm-shrink.sh" && c.remote_rel == "Library/Caches/WSM/wsm-shrink.sh");
        CHECK(c.command == "taskpolicy -b zsh ~/Library/Caches/WSM/wsm-shrink.sh --leftovers-only");
        c = make_call(false, kTrim, "R", "");
        CHECK(c.command == "zsh ~/Library/Caches/WSM/wsm-trim.sh");
        c = make_call(true, kAppCheck, "R", "'/Applications/A B.app'");
        CHECK(c.command == "[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" app-check '/Applications/A B.app'");
        CHECK(fallback_code(199) && fallback_code(127) && !fallback_code(0) && !fallback_code(1) && !fallback_code(-1));
        CHECK(probe_says_yes("yes\n") && !probe_says_yes("no\n") && !probe_says_yes(""));
        // Every tool's fallback script exists in the repository (argv[1]: the repository root).
        for (const Tool* t : {&kTrim, &kDesktop, &kSystemIcons, &kAppCheck, &kInstallApp, &kShrink, &kSimTune}) {
            CHECK(std::string(t->script).find('/') == std::string::npos && std::string(t->sub).find(' ') == std::string::npos);
            if (argc > 1) {
                FILE* f = std::fopen((std::string(argv[1]) + "/src/wsm-guest/agent/" + t->script).c_str(), "r");
                CHECK(f != nullptr);
                if (f) std::fclose(f);
            }
        }
    }
#if !defined(_WIN32)
    {
        char tmpl[] = "/tmp/wsm-guest-tool.XXXXXX";
        const char* d = mkdtemp(tmpl);
        CHECK(d != nullptr);
        if (d) {
            const std::string home = std::string(d) + "/home dir";   // a space, like real homes can have
            mkdir(home.c_str(), 0700);
            std::string out;
            CHECK(sh(home, probe_command(), &out) == 0 && !probe_says_yes(out));
            // No wsmg: the wsmg-first command exits 127 (the caller falls back).
            CHECK(sh(home, make_call(true, kAppCheck, "R", "'/Applications/A B.app'").command, &out) == kNoWsmg);
            // A wsmg that echoes its arguments.
            mkdir((home + "/bin").c_str(), 0700);
            const std::string w = home + "/bin/wsmg";
            if (FILE* f = fopen(w.c_str(), "w")) { fputs("#!/bin/sh\necho \"wsmg:$1:$2\"\n", f); fclose(f); }
            chmod(w.c_str(), 0755);
            CHECK(sh(home, probe_command(), &out) == 0 && probe_says_yes(out));
            CHECK(sh(home, make_call(true, kAppCheck, "R", "'/Applications/A B.app'").command, &out) == 0 && out == "wsmg:app-check:/Applications/A B.app\n");
            CHECK(sh(home, make_call(true, kShrink, "R", "--leftovers-only", "env ").command, &out) == 0 && out == "wsmg:shrink:--leftovers-only\n");
            std::string rm = "rm -rf '" + std::string(d) + "'";
            CHECK(std::system(rm.c_str()) == 0);
        }
    }
#endif
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_guest_tool_tests: ok\n";
    return 0;
}
