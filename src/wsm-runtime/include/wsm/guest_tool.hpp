#pragma once
// Host calls to guest scripts, preferring the installed guest payload (docs/guest-bundle.md, "Migration").
// When ~/bin/wsmg exists the host runs `wsmg <subcommand> ARGS` (the scripts of the payload wsmd installed
// and checked); otherwise it copies src\wsm-guest\agent\<script> into ~/Library/Caches/WSM and runs it with
// zsh, as before. Pure (unit tested in tests/wsm_guest_tool_tests.cpp); WindowStreamer::run_guest_tool
// does the copying and running.
#include <string>

namespace wsm::runtime::guesttool {

// The exit code a wsmg-first command returns when ~/bin/wsmg is missing (chosen to be one no script uses).
inline constexpr int kNoWsmg = 199;
// Run the copied script instead: wsmg is missing, or (127) wsmg found its payload broken ("missing file").
// A script's own 127 (a command not found) also gets one rerun of the copied script; that is what the host
// ran before the payload existed.
inline bool fallback_code(int rc) { return rc == kNoWsmg || rc == 127; }

struct Tool {
    const char* sub;      // wsmg subcommand
    const char* script;   // file in src/wsm-guest/agent (the fallback)
};
inline constexpr Tool kTrim{"trim", "wsm-trim.sh"};
inline constexpr Tool kDesktop{"desktop", "wsm-desktop.sh"};
inline constexpr Tool kSystemIcons{"system-icons", "wsm-system-icons.sh"};
inline constexpr Tool kAppCheck{"app-check", "wsm-app-check.sh"};
inline constexpr Tool kInstallApp{"install-app", "wsm-install.sh"};
inline constexpr Tool kShrink{"shrink", "wsm-shrink.sh"};
inline constexpr Tool kSimTune{"sim-tune", "wsm-sim-tune.sh"};
inline constexpr Tool kTimezone{"timezone", "wsm-timezone.sh"};   // plain sh (the fallback runs it with zsh)

struct Call {
    bool copy = false;          // copy local_path to remote_rel (relative to $HOME) before running
    std::string local_path;     // <wsm_root>\src\wsm-guest\agent\<script>
    std::string remote_rel;     // Library/Caches/WSM/<script>
    std::string command;        // the shell command for guest_exec
};

// args: already shell-quoted by the caller (as the old command lines were). prefix: e.g. "taskpolicy -b ".
inline Call make_call(bool use_wsmg, const Tool& t, const std::string& wsm_root, const std::string& args,
                      const std::string& prefix = {}) {
    Call c;
    const std::string tail = args.empty() ? std::string() : " " + args;
    if (use_wsmg) {
        c.command = "[ -x \"$HOME/bin/wsmg\" ] || exit " + std::to_string(kNoWsmg) + "; " + prefix + "\"$HOME/bin/wsmg\" " + t.sub + tail;
        return c;
    }
    c.copy = true;
    c.local_path = wsm_root + "\\src\\wsm-guest\\agent\\" + t.script;
    c.remote_rel = std::string("Library/Caches/WSM/") + t.script;
    c.command = prefix + "zsh ~/" + c.remote_rel + tail;
    return c;
}

// The probe run once per connection: prints "yes" when the payload's wsmg is there.
inline const char* probe_command() { return "[ -x \"$HOME/bin/wsmg\" ] && echo yes || echo no"; }
inline bool probe_says_yes(const std::string& out) { return out.rfind("yes", 0) == 0; }

}  // namespace wsm::runtime::guesttool
