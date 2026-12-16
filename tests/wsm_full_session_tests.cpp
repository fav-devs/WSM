// Full session (docs/full-session.md): account naming, password generation, settings, state machine,
// secret storage and the controller's sequencing against a fake guest. No VM, no network.
#include "wsm/full_session.hpp"
#include "wsm/full_session_ctl.hpp"
#include "wsm/session_secret.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

using namespace wsm::runtime::fullsession;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

static void test_names() {
    CHECK(valid_account_name("wsmfull"));
    CHECK(valid_account_name("ada_2"));
    CHECK(!valid_account_name("wsm"));          // the rootless account is never ours
    CHECK(!valid_account_name("root"));
    CHECK(!valid_account_name("Admin"));
    CHECK(!valid_account_name("_spotlight"));
    CHECK(!valid_account_name("1abc"));
    CHECK(!valid_account_name("a b"));
    CHECK(!valid_account_name(""));
    CHECK(!valid_account_name(std::string(32, 'a')));
    CHECK(valid_account_name(std::string(31, 'a')));
    CHECK(sanitize_account_name("Ada Lovelace!") == "adalovelace");
    CHECK(sanitize_account_name("  ") == "wsmfull");
    CHECK(sanitize_account_name("wsm") == "wsmfull");
    CHECK(sanitize_account_name("123") == "wsmfull");
    CHECK(sanitize_account_name("9bob") == "bob");
    CHECK(sanitize_account_name(std::string(80, 'x')).size() == 31);
}

static void test_password() {
    auto os = [](uint8_t* b, size_t n) { return secure_random(b, n); };
    const std::string p = generate_password(os);
    CHECK(p.size() == 24);
    for (char c : p) CHECK(password_alphabet().find(c) != std::string::npos);
    CHECK(password_entropy_bits(password_alphabet().size(), p.size()) >= 128.0);
    CHECK(plausible_password(p));
    CHECK(p != generate_password(os));
    CHECK(password_alphabet().find('0') == std::string::npos && password_alphabet().find('l') == std::string::npos);
    CHECK(typeable_at_login(p));
    // A failing source yields nothing, never a weak password.
    CHECK(generate_password([](uint8_t*, size_t) { return false; }).empty());
    // Rejection sampling: bytes >= limit are skipped (no modulo bias). Three calls of 0xFF, then 0x05 forever:
    // every character must come from the 0x05 bytes.
    const unsigned limit = 256u - (256u % static_cast<unsigned>(password_alphabet().size()));
    int calls = 0;
    auto biased = [&](uint8_t* b, size_t n) { const uint8_t v = ++calls <= 3 ? 0xFF : 0x05; for (size_t i = 0; i < n; ++i) b[i] = v; return true; };
    const std::string q = generate_password(biased);
    CHECK(q == std::string(24, password_alphabet()[5]) && calls == 4);
    CHECK(limit % password_alphabet().size() == 0);
    // Real randomness: 2000 passwords, no repeats, every symbol appears.
    std::set<std::string> all; std::set<char> syms;
    for (int i = 0; i < 2000; ++i) { auto q = generate_password(os); all.insert(q); syms.insert(q.begin(), q.end()); }
    CHECK(all.size() == 2000 && syms.size() == password_alphabet().size());
    CHECK(!plausible_password("short") && !plausible_password("has space in it here") && !plausible_password(std::string(200, 'a')));
}

static void test_settings() {
    Settings s;
    CHECK(s.account == "wsmfull" && s.sign_in == SignIn::LoginWindow && !s.admin && !s.force_logout && s.match_windows_region && !s.set_time_zone);
    std::string err;
    CHECK(merge_settings_json("{\"sign_in\":\"auto\",\"admin\":true}", s, err));
    CHECK(s.sign_in == SignIn::Auto && s.admin && s.account == "wsmfull");
    CHECK(merge_settings_json("{ \"account\" : \"ada\" , \"force_logout\": true }", s, err) && s.account == "ada" && s.force_logout && s.admin);
    Settings keep = s;
    CHECK(!merge_settings_json("{\"sign_in\":\"sometimes\"}", s, err) && s.sign_in == keep.sign_in);
    CHECK(!merge_settings_json("{\"account\":\"wsm\"}", s, err) && s.account == "ada");
    CHECK(!merge_settings_json("{\"admin\":\"yes\"}", s, err));
    CHECK(!merge_settings_json("nope", s, err));
    CHECK(!merge_settings_json("{\"account\":\"Bad Name\",\"admin\":false}", s, err) && s.admin);   // nothing applied on error
    Settings r;
    CHECK(merge_settings_json(settings_json(s), r, err) && r.account == s.account && r.sign_in == s.sign_in && r.admin == s.admin && r.force_logout == s.force_logout);
    SignIn si;
    CHECK(parse_sign_in("login_window", si) && si == SignIn::LoginWindow && parse_sign_in("auto", si) && si == SignIn::Auto && !parse_sign_in("", si));
}

static void test_states() {
    State s = State::Off;
    for (Event e : {Event::Start, Event::VmReady, Event::AccountReady, Event::RootlessLeft, Event::LoginShown, Event::SignedIn}) CHECK(transition(s, e));
    CHECK(s == State::Active);
    CHECK(transition(s, Event::StopRequested) && s == State::Stopping);
    CHECK(transition(s, Event::FullSessionLeft) && transition(s, Event::RootlessBack) && s == State::Off);
    CHECK(!transition(s, Event::StopRequested));            // nothing to stop
    CHECK(!transition(s, Event::SignedIn));
    s = State::Off; transition(s, Event::Start);
    CHECK(!transition(s, Event::Start));                    // already starting
    CHECK(transition(s, Event::Error) && s == State::Failed && transition(s, Event::Start) && s == State::StartingVm);
    s = State::Failed; CHECK(transition(s, Event::Reset) && s == State::Off);
    s = State::LoginScreen; CHECK(transition(s, Event::SignedIn) && s == State::Active);   // login window mode: the user signs in
    s = State::Active; CHECK(transition(s, Event::ConsoleBecameRootless) && s == State::Off);
    CHECK(!rootless_suspended(State::Off) && !rootless_suspended(State::StartingVm) && rootless_suspended(State::Active) && rootless_suspended(State::LoginScreen));
    CHECK(login_window_expected(State::LoginScreen) && !login_window_expected(State::Off));
    for (State st : {State::Off, State::Active, State::Failed, State::LeavingRootless}) { State p; CHECK(parse_state(state_name(st), p) && p == st); }
    CHECK(classify_console("wsm\n", "wsmfull") == Console::Rootless && classify_console("wsmfull", "wsmfull") == Console::FullSession &&
          classify_console("root\r\n", "wsmfull") == Console::LoginWindow && classify_console("", "x") == Console::Unknown && classify_console("bob", "wsmfull") == Console::Other);
}

static void test_script_vars() {
    Settings s; s.account = "ada"; s.admin = true; s.set_time_zone = false;
    const std::string v = account_script_vars(s, "UEFTU1dPUkQ=", "en-GB", "en_GB", "Europe/London", "com.apple.keylayout.British", "British");
    CHECK(v.find("WSM_FS_USER='ada'") != std::string::npos && v.find("WSM_FS_ADMIN=1") != std::string::npos);
    CHECK(v.find("WSM_FS_PW_B64='UEFTU1dPUkQ='") != std::string::npos);
    CHECK(v.find("WSM_FS_TZ") == std::string::npos);      // the time zone is opt-in
    s.set_time_zone = true;
    CHECK(account_script_vars(s, "x", "", "", "Europe/London", "", "").find("WSM_FS_TZ='Europe/London'") != std::string::npos);
    s.match_windows_region = false;
    CHECK(account_script_vars(s, "x", "en-GB", "en_GB", "", "k", "n").find("WSM_FS_LANG") == std::string::npos);
    CHECK(sh_quote("a'b") == "'a'\\''b'");
}

static std::string temp_root() {
    auto p = std::filesystem::temp_directory_path() / ("wsm-fs-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    std::filesystem::create_directories(p / "runtime" / "config");
    return p.string();
}

static void test_secret() {
    const std::string root = temp_root();
    CHECK(!password_exists(root));
    const std::string pw = new_password();
    std::string err;
    CHECK(store_password(root, pw, err) && password_exists(root));
    std::string raw;
    { std::ifstream f(secret_path(root), std::ios::binary);
    raw.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }
    CHECK(!raw.empty() && raw.find(pw) == std::string::npos);     // DPAPI blob, not plain text
    std::string back;
    CHECK(load_password(root, back, err) && back == pw);
    CHECK(!store_password(root, "short", err));
    CHECK(delete_password(root) && !password_exists(root) && !load_password(root, back, err));
    { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
}

// ---- controller against a fake guest ---------------------------------------------------------------------
struct Fake {
    std::mutex cm; std::string con_ = "wsm";
    std::string con() { std::lock_guard<std::mutex> l(cm); return con_; }
    void set_con(const std::string& v) { std::lock_guard<std::mutex> l(cm); con_ = v; }
    bool refuse_logout = false, no_typing_effect = false, vm = true, restart_needed = false;
    int ensure_calls = 0, suspend_on = 0, suspend_off = 0, opens = 0, closes = 0, reboots = 0, account_scripts = 0;
    std::string typed, last_pw;
    bool forced = false;
    int menu_installs = 0;
    std::atomic<bool> mac_request{false};       // "Log Out and Go Back to Windows Apps" in the Mac session
    std::vector<std::string> log;
    Hooks hooks() {
        Hooks h;
        h.ensure_vm = [this](bool, bool restart_ok, std::string& e) { ++ensure_calls; if (restart_needed && !restart_ok) { e = "restart_required"; return Hooks::Vm::RestartRequired; } return Hooks::Vm::Ready; };
        h.guest_script = [this](const std::string& s, std::string* out, uint32_t) {
            if (s.find("WSM_FS_USER=") != std::string::npos) { ++account_scripts; return 0; }
            if (s.find("session-menu install") != std::string::npos) { ++menu_installs; return 0; }
            if (s.find("session-request") != std::string::npos && s.find("head -c") != std::string::npos) {
                if (out && mac_request.exchange(false)) *out = "stop\n";
                return 0;
            }
            if (s.find("aevtrlgo") != std::string::npos) { if (!refuse_logout) set_con("root"); return 0; }
            if (s.find("pkill -KILL") != std::string::npos) { forced = true; set_con("root"); return 0; }
            return 0;
        };
        h.guest_exec = [this](const std::string& c, std::string* out, uint32_t) {
            if (c.find("/dev/console") != std::string::npos) { if (out) *out = con() + "\n"; return 0; }
            if (c.find("pgrep") != std::string::npos) { if (out) *out = "yes\n"; return 0; }
            if (c.find("shutdown -r") != std::string::npos) { ++reboots; set_con("wsm"); return 0; }
            return 0;
        };
        h.type_text = [this](const std::string& t) { typed += t + "|"; last_pw = t; return true; };
        h.press = [this](const std::string& k) {
            typed += "<" + k + ">";
            if (k == "ret" && !no_typing_effect) { const auto a = typed.find("|<tab>"); set_con(typed.substr(0, a)); typed.clear(); }
            return true;
        };
        h.rootless_suspend = [this](bool on) { (on ? suspend_on : suspend_off)++; };
        h.open_desktop = [this](std::string&) { ++opens; return true; };
        h.close_desktop = [this] { ++closes; };
        h.vm_running = [this] { return vm; };
        h.rootless_password = [](std::string& pw) { pw = "rootlessPass123"; return true; };
        h.log = [this](const std::string& l) { log.push_back(l); };
        h.sleep_ms = [](int) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
        return h;
    }
};

static std::string make_root_with_script() {
    const std::string root = temp_root();
    std::filesystem::create_directories(std::filesystem::path(root) / "src" / "wsm-guest" / "agent");
    std::ofstream(root + "\\src\\wsm-guest\\agent\\wsm-fullsession-account.sh") << "#!/bin/sh\nexit 0\n";
    return root;
}

static void test_controller() {
    {   // login window mode: the user signs in by hand, then Stop returns to the rootless account
        const std::string root = make_root_with_script();
        Fake f; FullSessionController c(root, f.hooks());
        c.run_start_sync(false);
        CHECK(c.state() == State::LoginScreen);
        CHECK(f.account_scripts == 1 && f.suspend_on == 1 && f.opens == 1 && f.con() == "root");
        CHECK(password_exists(root));                          // generated, stored, never asked from anyone
        f.set_con("wsmfull");                                 // the person typed the password into the login window
        for (int i = 0; i < 200 && c.state() != State::Active; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(c.state() == State::LoginScreen || c.state() == State::Active);   // the monitor polls every ~8 simulated seconds
        c.run_stop_sync();
        CHECK(c.state() == State::Off && f.con() == "wsm" && f.suspend_off == 1 && f.closes == 1);
        std::string st = c.status_json();
        CHECK(st.find("\"state\":\"off\"") != std::string::npos && st.find("password_saved\":true") != std::string::npos);
        std::string pw, e; load_password(root, pw, e);
        CHECK(st.find(pw) == std::string::npos);               // status never carries the password
        for (auto& l : f.log) CHECK(l.find(pw) == std::string::npos);
        c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // auto sign-in: the host types name, Tab, password, Enter
        const std::string root = make_root_with_script();
        Fake f; FullSessionController c(root, f.hooks());
        std::string err; CHECK(c.set_settings("{\"sign_in\":\"auto\"}", err));
        c.run_start_sync(false);
        CHECK(c.state() == State::Active && f.con() == "wsmfull");
        std::string pw, e; load_password(root, pw, e);
        CHECK(f.last_pw == pw);
        c.run_stop_sync();
        CHECK(c.state() == State::Off && f.con() == "wsm" && f.last_pw == "rootlessPass123");
        for (auto& l : f.log) CHECK(l.find(pw) == std::string::npos);
        c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // an app refuses to quit: nothing is forced, the rootless session machinery comes back
        const std::string root = make_root_with_script();
        Fake f; f.refuse_logout = true; FullSessionController c(root, f.hooks());
        c.run_start_sync(false);
        CHECK(c.state() == State::Failed && f.suspend_off == 1 && !f.forced && f.con() == "wsm");
        CHECK(c.status_json().find("did not quit") != std::string::npos);
        // with the setting on it is forced
        std::string err; CHECK(c.set_settings("{\"force_logout\":true}", err));
        c.run_start_sync(false);
        CHECK(f.forced && c.state() == State::LoginScreen);
        c.run_stop_sync(); c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // resource profiles: a too small running macOS is never restarted without consent
        const std::string root = make_root_with_script();
        Fake f; f.restart_needed = true; FullSessionController c(root, f.hooks());
        c.run_start_sync(false);
        CHECK(c.state() == State::Off && c.status_json().find("restart_required") != std::string::npos && f.suspend_on == 0);
        c.run_start_sync(true);
        CHECK(c.state() == State::LoginScreen);
        c.run_stop_sync(); c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // typing did not log in on the way back: clean restart (the rootless account auto-logs in at boot)
        const std::string root = make_root_with_script();
        Fake f; FullSessionController c(root, f.hooks());
        c.run_start_sync(false);
        f.no_typing_effect = true;
        c.run_stop_sync();
        CHECK(c.state() == State::Off && f.reboots == 1);
        c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // the Mac session's menu asks to go back: the monitor picks it up and stops the session like Stop does
        const std::string root = make_root_with_script();
        Fake f; FullSessionController c(root, f.hooks());
        std::string err; CHECK(c.set_settings("{\"sign_in\":\"auto\"}", err));
        c.run_start_sync(false);
        CHECK(c.state() == State::Active && f.menu_installs == 1);
        f.mac_request = true;
        for (int i = 0; i < 400 && c.state() != State::Off; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(c.state() == State::Off && f.con() == "wsm" && !f.mac_request && f.suspend_off == 1);
        std::string e2; CHECK(c.stop(e2));                    // nothing left to stop
        c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
    {   // the account of the settings can never be the rootless one; account cannot change while running
        const std::string root = make_root_with_script();
        Fake f; FullSessionController c(root, f.hooks());
        std::string err;
        CHECK(!c.set_settings("{\"account\":\"wsm\"}", err));
        c.run_start_sync(false);
        CHECK(!c.set_settings("{\"account\":\"other\"}", err));
        c.run_stop_sync(); c.join(); { std::error_code ec_; std::filesystem::remove_all(root, ec_); };
    }
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    test_names(); test_password(); test_settings(); test_states(); test_script_vars(); test_secret(); test_controller();
    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("wsm_full_session_tests: all passed\n");
    return 0;
}
