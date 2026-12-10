#pragma once
// Full macOS session (docs/full-session.md): a dedicated macOS account and a whole Mac login instead of
// rootless per-app windows. Pure logic (no OS dependencies) so wsm_full_session_tests covers it:
// account naming, password generation, settings JSON, the session state machine and the guest scripts.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace wsm::runtime::fullsession {

// ---- account naming ---------------------------------------------------------------------------------
inline constexpr const char* kRootlessUser = "wsm";      // the rootless account: never touched by this feature
inline constexpr const char* kDefaultUser = "wsmfull";

// macOS short names we refuse (system accounts, the rootless account and names that confuse sudo/ssh).
inline bool reserved_account(const std::string& n) {
    static const char* const names[] = {"wsm", "root", "admin", "daemon", "nobody", "guest", "shared", "sudo", "staff",
                                        "wheel", "system", "operator", "ftp", "mail", "www", "sshd", "wsmd"};
    for (const char* r : names) if (n == r) return true;
    return n.rfind("_", 0) == 0;
}

// Short name rules: lowercase letter first, then lowercase letters, digits or '_', 1..31 characters.
inline bool valid_account_name(const std::string& n) {
    if (n.empty() || n.size() > 31) return false;
    if (!(n[0] >= 'a' && n[0] <= 'z')) return false;
    for (char c : n) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return !reserved_account(n);
}

// Turns what a person typed into a valid short name: "Ada Lovelace!" -> "adalovelace". Falls back to the default.
inline std::string sanitize_account_name(const std::string& typed) {
    std::string out;
    for (char c : typed) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) && u < 128) out.push_back(static_cast<char>(std::tolower(u)));
        else if (c == '_' || c == '-' || c == ' ' || c == '.') { if (c == '_') out.push_back('_'); }
        if (out.size() >= 31) break;
    }
    while (!out.empty() && !(out[0] >= 'a' && out[0] <= 'z')) out.erase(out.begin());   // must start with a letter
    return valid_account_name(out) ? out : std::string(kDefaultUser);
}

// ---- password generation ----------------------------------------------------------------------------
// Letters and digits only, without look-alikes (0 O 1 l I): it can be typed on any keyboard layout (the
// login window gets it through key events) and read aloud. 24 characters from 56 symbols = ~139 bits.
inline const std::string& password_alphabet() {
    static const std::string a = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
    return a;
}
inline constexpr int kPasswordLength = 24;

inline double password_entropy_bits(size_t alphabet_size, size_t length) {
    return alphabet_size < 2 ? 0.0 : length * std::log2(static_cast<double>(alphabet_size));
}

// `random_bytes(buf, n)` must fill n cryptographically random bytes (BCryptGenRandom on Windows). Rejection
// sampling keeps every symbol equally likely (no modulo bias). Returns an empty string if the source fails.
inline std::string generate_password(const std::function<bool(uint8_t*, size_t)>& random_bytes, int length = kPasswordLength) {
    const std::string& alpha = password_alphabet();
    const unsigned limit = 256u - (256u % static_cast<unsigned>(alpha.size()));      // accept [0, limit)
    std::string out;
    std::vector<uint8_t> buf(64);
    while (static_cast<int>(out.size()) < length) {
        if (!random_bytes(buf.data(), buf.size())) return {};
        for (uint8_t b : buf) {
            if (b >= limit) continue;
            out.push_back(alpha[b % alpha.size()]);
            if (static_cast<int>(out.size()) == length) break;
        }
    }
    return out;
}

// A password WSM can type into the login window and macOS accepts: 12..128 printable ASCII, no spaces.
inline bool plausible_password(const std::string& p) {
    if (p.size() < 12 || p.size() > 128) return false;
    for (unsigned char c : p) if (c <= 32 || c >= 127) return false;
    return true;
}

// ---- settings ---------------------------------------------------------------------------------------
enum class SignIn { LoginWindow, Auto };

struct Settings {
    std::string account = kDefaultUser;
    SignIn sign_in = SignIn::LoginWindow;    // "login window" or "auto sign in as <account>"
    bool admin = false;                      // standard by default
    bool force_logout = false;               // log the rootless session out even if an app asks to save first
    bool match_windows_region = true;        // language / region / keyboard of the new account from Windows
    bool set_time_zone = false;              // time zone is a machine setting (also changes the rootless user's clock)
    bool desktop_profile = true;             // use the "desktop" resource profile when profiles are on
};

inline const char* sign_in_name(SignIn s) { return s == SignIn::Auto ? "auto" : "login_window"; }
inline bool parse_sign_in(const std::string& v, SignIn& out) {
    if (v == "auto" || v == "auto_sign_in" || v == "autologin") { out = SignIn::Auto; return true; }
    if (v == "login_window" || v == "login" || v == "loginwindow") { out = SignIn::LoginWindow; return true; }
    return false;
}

namespace detail {
inline size_t find_key(const std::string& j, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return k;
    k = j.find(':', k + needle.size());
    if (k == std::string::npos) return k;
    ++k;
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    return k;
}
inline bool get_bool(const std::string& j, const std::string& key, bool& out, bool& bad) {
    const size_t k = find_key(j, key);
    if (k == std::string::npos) return false;
    if (j.compare(k, 4, "true") == 0) { out = true; return true; }
    if (j.compare(k, 5, "false") == 0) { out = false; return true; }
    bad = true;
    return false;
}
inline bool get_string(const std::string& j, const std::string& key, std::string& out, bool& bad) {
    size_t k = find_key(j, key);
    if (k == std::string::npos) return false;
    if (k >= j.size() || j[k] != '"') { bad = true; return false; }
    out.clear();
    for (++k; k < j.size() && j[k] != '"'; ++k) {
        if (j[k] == '\\' && k + 1 < j.size()) ++k;
        out.push_back(j[k]);
    }
    return true;
}
} // namespace detail

// Merges a (partial) JSON object into `s`. A wrong type or an unusable value is an error and leaves `s` unchanged.
inline bool merge_settings_json(const std::string& json, Settings& s, std::string& err) {
    if (json.find('{') == std::string::npos) { err = "body must be a JSON object"; return false; }
    Settings n = s;
    bool bad = false;
    std::string str;
    if (detail::get_string(json, "sign_in", str, bad)) {
        if (!parse_sign_in(str, n.sign_in)) { err = "sign_in must be login_window or auto"; return false; }
    }
    if (detail::get_string(json, "account", str, bad)) {
        if (!valid_account_name(str)) { err = "account must be 1-31 lowercase letters, digits or _, start with a letter, and not be wsm/root/admin"; return false; }
        n.account = str;
    }
    detail::get_bool(json, "admin", n.admin, bad);
    detail::get_bool(json, "force_logout", n.force_logout, bad);
    detail::get_bool(json, "match_windows_region", n.match_windows_region, bad);
    detail::get_bool(json, "set_time_zone", n.set_time_zone, bad);
    detail::get_bool(json, "desktop_profile", n.desktop_profile, bad);
    if (bad) { err = "a field has the wrong type"; return false; }
    s = n;
    return true;
}

inline std::string json_escape(const std::string& v) {
    std::string o;
    for (char c : v) { if (c == '"' || c == '\\') o.push_back('\\'); if (c == '\n' || c == '\r') c = ' '; o.push_back(c); }
    return o;
}
inline std::string settings_json(const Settings& s) {
    return std::string("{\"account\":\"") + json_escape(s.account) + "\",\"sign_in\":\"" + sign_in_name(s.sign_in) +
           "\",\"admin\":" + (s.admin ? "true" : "false") + ",\"force_logout\":" + (s.force_logout ? "true" : "false") +
           ",\"match_windows_region\":" + (s.match_windows_region ? "true" : "false") +
           ",\"set_time_zone\":" + (s.set_time_zone ? "true" : "false") +
           ",\"desktop_profile\":" + (s.desktop_profile ? "true" : "false") + "}";
}

// ---- state machine ----------------------------------------------------------------------------------
// off -> starting_vm -> preparing_account -> leaving_rootless -> login_screen -> signing_in -> active
// active -> stopping -> returning_rootless -> off.   Any step can fail; `failed` keeps the reason and can be retried.
enum class State { Off, StartingVm, PreparingAccount, LeavingRootless, LoginScreen, SigningIn, Active,
                   Stopping, ReturningRootless, Failed };
enum class Event { Start, VmReady, AccountReady, RootlessLeft, LoginShown, SignedIn, StopRequested,
                   FullSessionLeft, RootlessBack, Error, Reset, ConsoleBecameRootless };

inline const char* state_name(State s) {
    switch (s) {
        case State::Off: return "off";
        case State::StartingVm: return "starting_vm";
        case State::PreparingAccount: return "preparing_account";
        case State::LeavingRootless: return "leaving_rootless";
        case State::LoginScreen: return "login_screen";
        case State::SigningIn: return "signing_in";
        case State::Active: return "active";
        case State::Stopping: return "stopping";
        case State::ReturningRootless: return "returning_rootless";
        case State::Failed: return "failed";
    }
    return "off";
}
inline bool parse_state(const std::string& n, State& out) {
    for (State s : {State::Off, State::StartingVm, State::PreparingAccount, State::LeavingRootless, State::LoginScreen,
                    State::SigningIn, State::Active, State::Stopping, State::ReturningRootless, State::Failed})
        if (n == state_name(s)) { out = s; return true; }
    return false;
}

// Returns false (state unchanged) for an event that makes no sense in `s`.
inline bool transition(State& s, Event e) {
    State n = s;
    switch (e) {
        case Event::Start:
            if (s == State::Off || s == State::Failed) n = State::StartingVm; else return false; break;
        case Event::VmReady:           if (s == State::StartingVm) n = State::PreparingAccount; else return false; break;
        case Event::AccountReady:      if (s == State::PreparingAccount) n = State::LeavingRootless; else return false; break;
        case Event::RootlessLeft:      if (s == State::LeavingRootless) n = State::LoginScreen; else return false; break;
        case Event::LoginShown:        if (s == State::LoginScreen) n = State::SigningIn; else return false; break;
        case Event::SignedIn:
            if (s == State::SigningIn || s == State::LoginScreen) n = State::Active; else return false; break;
        case Event::StopRequested:
            if (s == State::Active || s == State::LoginScreen || s == State::SigningIn || s == State::Failed) n = State::Stopping;
            else if (s == State::Off) return false;
            else return false;
            break;
        case Event::FullSessionLeft:   if (s == State::Stopping) n = State::ReturningRootless; else return false; break;
        case Event::RootlessBack:      if (s == State::ReturningRootless) n = State::Off; else return false; break;
        case Event::Error:             if (s == State::Off || s == State::Failed) return false; n = State::Failed; break;
        case Event::Reset:             if (s == State::Failed) n = State::Off; else return false; break;
        // The macOS console is the rootless user's again (someone logged in as "wsm" at the login window, or the
        // VM was restarted): the full session is over, nothing to stop.
        case Event::ConsoleBecameRootless:
            if (s == State::Active || s == State::LoginScreen || s == State::SigningIn || s == State::LeavingRootless) n = State::Off;
            else return false;
            break;
    }
    s = n;
    return true;
}

// Rootless machinery (window streamer, per-window capture, trim, idle pause, "no windows" shutdown) must stay
// quiet in every state where the console is not the rootless user's.
inline bool rootless_suspended(State s) {
    return s != State::Off && s != State::StartingVm && s != State::PreparingAccount && s != State::Failed;
}
// The VM must not be paused/shut down by the idle rules and the "stuck at the login window" restart is forbidden.
inline bool login_window_expected(State s) {
    return s == State::LeavingRootless || s == State::LoginScreen || s == State::SigningIn || s == State::Stopping ||
           s == State::ReturningRootless || s == State::Active;
}
inline bool busy_state(State s) { return s != State::Off && s != State::Active && s != State::Failed; }

// ---- what the guest says about the console ------------------------------------------------------------
// Output of the console probe (`stat -f %Su /dev/console`): "wsm", the full-session account, "root" (login window) or "".
enum class Console { Unknown, Rootless, FullSession, LoginWindow, Other };
inline Console classify_console(const std::string& probe_output, const std::string& full_account) {
    std::string t = probe_output;
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(t.begin());
    if (t.empty()) return Console::Unknown;
    if (t == kRootlessUser) return Console::Rootless;
    if (t == full_account) return Console::FullSession;
    if (t == "root") return Console::LoginWindow;
    return Console::Other;
}

// ---- guest scripts ----------------------------------------------------------------------------------
inline std::string sh_quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "'\\''"; else o.push_back(c); }
    return o + "'";
}

// Variables prepended to wsm-fullsession-account.sh (the password only as base64 text, never in a command line).
inline std::string account_script_vars(const Settings& s, const std::string& password_b64, const std::string& lang,
                                       const std::string& locale, const std::string& tz, const std::string& kbd_id,
                                       const std::string& kbd_name) {
    std::string v;
    v += "WSM_FS_USER=" + sh_quote(s.account) + "\n";
    v += "WSM_FS_FULL=" + sh_quote("WSM Full Session") + "\n";
    v += "WSM_FS_PW_B64=" + sh_quote(password_b64) + "\n";
    v += std::string("WSM_FS_ADMIN=") + (s.admin ? "1" : "0") + "\n";
    if (s.match_windows_region) {
        v += "WSM_FS_LANG=" + sh_quote(lang) + "\nWSM_FS_LOCALE=" + sh_quote(locale) + "\n";
        v += "WSM_FS_KBD_ID=" + sh_quote(kbd_id) + "\nWSM_FS_KBD_NAME=" + sh_quote(kbd_name) + "\n";
    }
    if (s.set_time_zone && !tz.empty()) v += "WSM_FS_TZ=" + sh_quote(tz) + "\n";
    return v;
}

// Characters the host can type into the login window with key events: what password_alphabet() and valid names use.
inline bool typeable_at_login(const std::string& s) {
    for (unsigned char c : s) if (!(std::isalnum(c) && c < 128) && c != '_') return false;
    return !s.empty();
}

// ---- the full-session account's menu (docs/wsm-menu.md) -------------------------------------------------
// WSM Companion runs in the full-session account too (`wsmg session-menu install`: a system-wide copy and a
// LaunchAgent for every Aqua login). "Log Out and Go Back to Windows Apps" there writes "stop" to this file;
// the monitor reads and removes it and stops the session the same way the Manager's Stop does. The folder is
// world-writable (sticky), so any local account can ask; all it can ask for is the end of the full session.
inline constexpr const char* kSessionRequestPath = "/Users/Shared/WSM/session-request";
inline constexpr size_t kSessionRequestMax = 64;

enum class SessionRequest { None, Stop };

// Prints the request's first line (at most kSessionRequestMax bytes) and removes the file. A link or
// anything but a plain file is removed unread. Always exits 0: no request is not an error.
inline std::string session_request_command(const std::string& path = kSessionRequestPath) {
    return "f=" + sh_quote(path) + "\n"
           "rmreq() { sudo -n /bin/rm -rf \"$f\" 2>/dev/null || /bin/rm -rf \"$f\" 2>/dev/null; }\n"
           "if [ -L \"$f\" ] || { [ -e \"$f\" ] && [ ! -f \"$f\" ]; }; then rmreq; exit 0; fi\n"
           "[ -f \"$f\" ] || exit 0\n"
           "head -c " + std::to_string(kSessionRequestMax) + " \"$f\" 2>/dev/null | head -n 1\n"
           "rmreq\nexit 0\n";
}

inline SessionRequest parse_session_request(const std::string& out) {
    std::string t = out.substr(0, kSessionRequestMax);
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
    while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(t.begin());
    return t == "stop" ? SessionRequest::Stop : SessionRequest::None;
}

// Run as the rootless account while it is still signed in (start of a full session): clears a stale
// request, then installs or refreshes the menu if this Mac's wsmg has it. Exit 3: no wsmg or too old.
inline std::string session_menu_install_command(const std::string& request_path = kSessionRequestPath) {
    return "f=" + sh_quote(request_path) + "\n"
           "sudo -n /bin/rm -rf \"$f\" 2>/dev/null || /bin/rm -rf \"$f\" 2>/dev/null\n"
           "W=\"$HOME/bin/wsmg\"\n"
           "if [ -x \"$W\" ] && \"$W\" commands 2>/dev/null | grep -qx session-menu; then \"$W\" session-menu install; exit $?; fi\n"
           "echo 'wsmg has no session-menu (update the guest payload)' >&2\nexit 3\n";
}

} // namespace wsm::runtime::fullsession
