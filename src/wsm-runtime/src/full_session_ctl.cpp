#include "wsm/full_session_ctl.hpp"
#include "wsm/session_secret.hpp"
#include "wsm/guest_app_path.hpp"
#include <chrono>
#include <fstream>
#include <iterator>

namespace wsm::runtime::fullsession {
namespace {
std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
std::string b64(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o; size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
    }
    if (i + 1 == in.size()) { const uint32_t v = uint8_t(in[i]) << 16; o += t[v >> 18]; o += t[(v >> 12) & 63]; o += "=="; }
    else if (i + 2 == in.size()) { const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8); o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += '='; }
    return o;
}
bool printable_ascii(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) if (c < 32 || c > 126) return false;
    return true;
}
}

FullSessionController::FullSessionController(std::string root, Hooks hooks) : root_(std::move(root)), h_(std::move(hooks)) {
    if (!h_.sleep_ms) h_.sleep_ms = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    if (!h_.log) h_.log = [](const std::string&) {};
    const std::string saved = read_text(root_ + "\\runtime\\config\\full-session.json");
    std::string err;
    if (!saved.empty()) merge_settings_json(saved, s_, err);
    std::string st; bool bad = false;
    if (detail::get_string(saved, "state", st, bad)) { State p; if (parse_state(st, p) && (p == State::Active || p == State::LoginScreen)) { state_ = p; suspend_flag_ = true; } }
}

FullSessionController::~FullSessionController() { join(); }

void FullSessionController::join() {
    stop_monitor_ = true;
    if (monitor_.joinable()) monitor_.join();
    if (job_.joinable()) job_.join();
}

Settings FullSessionController::settings() const { std::lock_guard<std::mutex> l(mu_); return s_; }
State FullSessionController::state() const { std::lock_guard<std::mutex> l(mu_); return state_; }

void FullSessionController::save_state() {
    std::string j;
    { std::lock_guard<std::mutex> l(mu_); j = settings_json(s_); j.pop_back(); j += std::string(",\"state\":\"") + state_name(state_) + "\"}"; }
    std::ofstream(root_ + "\\runtime\\config\\full-session.json", std::ios::trunc) << j << "\n";
}

bool FullSessionController::set_settings(const std::string& json, std::string& err) {
    {
        std::lock_guard<std::mutex> l(mu_);
        if (busy_state(state_)) { err = "The full session is changing state; try again in a moment."; return false; }
        Settings n = s_;
        if (!merge_settings_json(json, n, err)) return false;
        // Another account name while a session runs would orphan it.
        if (n.account != s_.account && (state_ == State::Active || state_ == State::LoginScreen)) { err = "Stop the full session before changing its account."; return false; }
        s_ = n;
    }
    save_state();
    return true;
}

void FullSessionController::set_state(State s, const std::string& note) {
    { std::lock_guard<std::mutex> l(mu_); state_ = s; note_ = note; if (s != State::Failed) error_.clear(); }
    h_.log(std::string("full session: ") + state_name(s) + (note.empty() ? "" : " (" + note + ")"));
    save_state();
}

void FullSessionController::fail(const std::string& why) {
    { std::lock_guard<std::mutex> l(mu_); state_ = State::Failed; error_ = why; note_.clear(); }
    h_.log("full session: failed: " + why);
    save_state();
}

void FullSessionController::launch(std::function<void()> job) {
    if (job_.joinable()) job_.join();
    job_ = std::thread(std::move(job));
}

std::string FullSessionController::console() {
    std::string out;
    if (!h_.guest_exec || h_.guest_exec("stat -f %Su /dev/console", &out, 15000) != 0) return {};
    return out;
}

bool FullSessionController::wait_console(const std::string& want, int seconds) {
    const Settings s = settings();
    for (int t = 0; t < seconds; t += 2) {
        const Console c = classify_console(console(), s.account);
        if ((want == kRootlessUser && c == Console::Rootless) || (want == s.account && c == Console::FullSession) ||
            (want == "root" && c == Console::LoginWindow)) return true;
        h_.sleep_ms(2000);
    }
    return false;
}

bool FullSessionController::ensure_account(std::string& err) {
    const Settings s = settings();
    std::string pw, perr;
    if (!password_exists(root_) || !load_password(root_, pw, perr)) {
        pw = new_password();
        if (pw.empty() || !store_password(root_, pw, err)) { if (err.empty()) err = "Could not create a password."; return false; }
    }
    const std::string body = read_text(root_ + "\\src\\wsm-guest\\agent\\wsm-fullsession-account.sh");
    if (body.empty()) { err = "wsm-fullsession-account.sh is missing from this WSM installation."; return false; }
    RegionInfo r;
    if (s.match_windows_region || s.set_time_zone) r = windows_region();
    // The login window must show name + password fields, so the account name can be typed whatever the tile list shows.
    const std::string script = account_script_vars(s, b64(pw), r.lang, r.locale, r.tz, r.kbd_id, r.kbd_name) + body +
        "\nsudo -n /usr/bin/defaults write /Library/Preferences/com.apple.loginwindow SHOWFULLNAME -bool true\n";
    pw.assign(pw.size(), '\0');
    const int rc = h_.guest_script(script, nullptr, 180000);
    if (rc != 0) {
        err = rc == 21 ? "macOS refused administrator commands (passwordless sudo is missing)."
            : rc == 22 ? "The macOS account could not be created."
            : rc == 23 ? "The macOS account password could not be set."
            : rc == 24 ? "The macOS home folder could not be created."
            : rc == 25 ? "A macOS account with that name already exists and WSM didn't create it. Pick another name for the full session."
            : "Preparing the macOS account failed (code " + std::to_string(rc) + ").";
        return false;
    }
    // The menu in the full session ("Log Out and Go Back to Windows Apps"). Optional: without it the session
    // is stopped from Windows as before.
    std::string mout;
    const int mrc = h_.guest_script(session_menu_install_command(), &mout, 120000);
    if (mrc != 0) h_.log("full session: no menu in the Mac session (wsmg session-menu, code " + std::to_string(mrc) + "); stop it from Windows");
    return true;
}

bool FullSessionController::logout_user(const std::string& user, bool force) {
    if (console().empty()) return false;
    const std::string q = sh_quote(user);
    const std::string script =
        "U=$(id -u " + q + ") || exit 1\n"
        "sudo -n launchctl asuser \"$U\" /usr/bin/osascript -e 'tell application \"loginwindow\" to \xC2\xAB" "event aevtrlgo\xC2\xBB' >/dev/null 2>&1\nexit 0\n";
    h_.guest_script(script, nullptr, 30000);
    if (wait_console("root", 30)) return true;
    if (!force) return false;
    h_.log("full session: graceful logout did not finish; forcing it");
    h_.guest_script("sudo -n /usr/bin/pkill -KILL -u " + q + " -x loginwindow; exit 0\n", nullptr, 30000);
    return wait_console("root", 30);
}

bool FullSessionController::type_login(const std::string& user, const std::string& pw) {
    if (!typeable_at_login(user) || !printable_ascii(pw) || !h_.type_text || !h_.press) return false;
    // Wait for the login window process, then give it a moment to put the Name field in focus.
    for (int i = 0; i < 20; ++i) {
        std::string out;
        if (h_.guest_exec("pgrep -x loginwindow >/dev/null && echo yes", &out, 15000) == 0 && out.find("yes") != std::string::npos) break;
        h_.sleep_ms(1000);
    }
    h_.sleep_ms(5000);
    return h_.type_text(user) && h_.press("tab") && h_.type_text(pw) && h_.press("ret");
}

bool FullSessionController::do_start(bool restart_ok) {
    const Settings s = settings();
    set_state(State::StartingVm);
    std::string err;
    switch (h_.ensure_vm(s.desktop_profile, restart_ok, err)) {
        case Hooks::Vm::Failed: fail(err.empty() ? "macOS did not start." : err); return false;
        case Hooks::Vm::RestartRequired: set_state(State::Off); { std::lock_guard<std::mutex> l(mu_); error_ = "restart_required"; } return false;
        case Hooks::Vm::Ready: break;
    }
    set_state(State::PreparingAccount);
    if (!ensure_account(err)) { fail(err); return false; }
    set_state(State::LeavingRootless);
    suspend_flag_ = true;
    h_.rootless_suspend(true);
    if (!logout_user(kRootlessUser, s.force_logout)) {
        h_.rootless_suspend(false); suspend_flag_ = false;
        fail("A Mac app in the rootless session did not quit (it may be asking to save). Save or close it, or turn on \"Force the rootless session to log out\" in the full-session settings.");
        return false;
    }
    set_state(State::LoginScreen, "login window");
    std::string derr;
    if (!h_.open_desktop(derr)) { /* the session still works; the desktop can be opened again */ h_.log("full session: desktop window: " + derr); }
    if (s.sign_in == SignIn::Auto) {
        set_state(State::SigningIn, "signing in as " + s.account);
        std::string pw, perr;
        if (!load_password(root_, pw, perr) || !type_login(s.account, pw)) {
            auto_failed_ = true;
            set_state(State::LoginScreen, "automatic sign-in did not work; sign in with the password from Settings");
        }
        pw.assign(pw.size(), '\0');
        if (!auto_failed_ && wait_console(s.account, 90)) { set_state(State::Active); }
        else if (!auto_failed_) { auto_failed_ = true; set_state(State::LoginScreen, "automatic sign-in did not finish; sign in with the password from Settings"); }
    }
    stop_monitor_ = false;
    if (monitor_.joinable()) monitor_.join();
    monitor_ = std::thread(&FullSessionController::monitor_loop, this);
    return true;
}

void FullSessionController::monitor_loop() {
    const Settings s = settings();
    int misses = 0;
    while (!stop_monitor_.load()) {
        for (int i = 0; i < 8 && !stop_monitor_.load(); ++i) h_.sleep_ms(1000);
        if (stop_monitor_.load()) break;
        State st = state();
        if (st != State::Active && st != State::LoginScreen && st != State::SigningIn) break;
        if (h_.vm_running && !h_.vm_running()) { suspend_flag_ = false; h_.close_desktop(); h_.rootless_suspend(false); set_state(State::Off, "macOS stopped"); break; }
        const Console c = classify_console(console(), s.account);
        if (c == Console::Unknown) { if (++misses > 6) { suspend_flag_ = false; h_.close_desktop(); h_.rootless_suspend(false); set_state(State::Off, "macOS is not answering"); break; } continue; }
        misses = 0;
        if (c == Console::FullSession && st != State::Active) set_state(State::Active);
        if (c == Console::FullSession && stop_requested_on_mac()) {
            h_.log("full session: the Mac session asked to go back to the Windows apps");
            std::string err;
            if (stop(err)) break;               // do_stop runs on the job thread and joins this one
            h_.log("full session: " + err);
            continue;
        }
        else if (c == Console::LoginWindow && st == State::Active) set_state(State::LoginScreen, "login window");
        else if (c == Console::Rootless) {              // someone signed in as the rootless user: the full session is over
            suspend_flag_ = false; h_.close_desktop(); h_.rootless_suspend(false); set_state(State::Off, "back in the rootless session"); break;
        }
    }
}

void FullSessionController::do_stop() {
    const Settings s = settings();
    stop_monitor_ = true;
    if (monitor_.joinable() && std::this_thread::get_id() != monitor_.get_id()) monitor_.join();
    set_state(State::Stopping);
    const Console c = classify_console(console(), s.account);
    bool out_ok = true;
    if (c == Console::FullSession) out_ok = logout_user(s.account, s.force_logout);
    if (!out_ok) {
        // The session stays up; the desktop window stays too. Nothing is forced unless the setting says so.
        set_state(State::Active, "an app in the full session did not quit (unsaved changes?); nothing was closed");
        stop_monitor_ = false; monitor_ = std::thread(&FullSessionController::monitor_loop, this);
        return;
    }
    set_state(State::ReturningRootless);
    std::string pw, perr;
    bool back = classify_console(console(), s.account) == Console::Rootless;
    if (!back && h_.rootless_password && h_.rootless_password(pw)) {
        type_login(kRootlessUser, pw);
        back = wait_console(kRootlessUser, 60);
    }
    pw.assign(pw.size(), '\0');
    if (!back) {
        // The rootless account logs in by itself at boot, so a clean restart is the sure way back.
        h_.log("full session: typed login did not finish; restarting macOS cleanly");
        h_.guest_exec("sync; sudo -n shutdown -r now", nullptr, 15000);
        h_.sleep_ms(15000);
    }
    suspend_flag_ = false;
    h_.close_desktop();
    h_.rootless_suspend(false);
    set_state(State::Off);
}

bool FullSessionController::start(bool restart_ok, std::string& err, std::string& code) {
    const State st = state();
    if (st == State::Active || st == State::LoginScreen || st == State::SigningIn) return show(err) ? true : (code = "failed", false);
    if (st != State::Off && st != State::Failed) { err = "The full session is already changing state."; code = "busy"; return false; }
    launch([this, restart_ok] { do_start(restart_ok); });
    return true;
}

void FullSessionController::run_start_sync(bool restart_ok) { do_start(restart_ok); }
void FullSessionController::run_stop_sync() { do_stop(); }

bool FullSessionController::stop(std::string& err) {
    const State st = state();
    if (st == State::Off) return true;
    if (st != State::Active && st != State::LoginScreen && st != State::SigningIn && st != State::Failed) { err = "The full session is changing state."; return false; }
    // One stop at a time. Without this a Stop from Windows and the Mac's request at the same moment would each
    // launch(): the second joins the first's do_stop, which is joining the monitor that made the second call.
    if (stop_pending_.exchange(true)) return true;
    launch([this] { do_stop(); stop_pending_ = false; });
    return true;
}

bool FullSessionController::stop_requested_on_mac() {
    std::string out;
    if (h_.guest_script(session_request_command(), &out, 15000) != 0) return false;
    return parse_session_request(out) == SessionRequest::Stop;
}

bool FullSessionController::show(std::string& err) {
    const State st = state();
    if (st != State::Active && st != State::LoginScreen && st != State::SigningIn) { err = "The full session is not running."; return false; }
    return h_.open_desktop(err);
}

void FullSessionController::recover() {
    // The daemon restarted while the session was up (persisted state): confirm with the guest before trusting it.
    const State st = state();
    if (st != State::Active && st != State::LoginScreen) return;
    launch([this] {
        const Settings s = settings();
        Console c = Console::Unknown;
        for (int i = 0; i < 30 && c == Console::Unknown; ++i) {
            if (h_.vm_running && !h_.vm_running()) break;
            c = classify_console(console(), s.account);
            if (c == Console::Unknown) h_.sleep_ms(4000);
        }
        if (c == Console::FullSession || c == Console::LoginWindow) {
            set_state(c == Console::FullSession ? State::Active : State::LoginScreen, "adopted after a restart");
            stop_monitor_ = false; monitor_ = std::thread(&FullSessionController::monitor_loop, this);
        } else { suspend_flag_ = false; h_.rootless_suspend(false); set_state(State::Off); }
    });
}

std::string FullSessionController::status_json() const {
    Settings s; State st; std::string note, error;
    { std::lock_guard<std::mutex> l(mu_); s = s_; st = state_; note = note_; error = error_; }
    std::string j = "{\"state\":\"" + std::string(state_name(st)) + "\",\"active\":" + (st == State::Active ? "true" : "false") +
                    ",\"busy\":" + (busy_state(st) ? "true" : "false") +
                    ",\"rootless_suspended\":" + (rootless_suspended(st) ? "true" : "false") +
                    ",\"password_saved\":" + (password_exists(root_) ? "true" : "false") +
                    ",\"note\":\"" + json_escape(note) + "\",\"error\":\"" + json_escape(error) + "\",\"settings\":" + settings_json(s) + "}";
    return j;
}
}
