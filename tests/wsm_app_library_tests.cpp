// App library tests (docs/app-library.md): versions, the updater's schedule, the Start menu plan, Explorer's registry
// plan, the guest output parsers, the store round trip, and the /api/library endpoints against a fake Host.
// Linux:  g++ -std=c++20 -Wall -Wextra -Werror -pthread -Isrc/wsm-runtime/include tests/wsm_app_library_tests.cpp -o /tmp/t && /tmp/t
#include "wsm/app_library_api.hpp"

#include <iostream>
#include <fstream>
#include <cstdio>
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <map>

using namespace wsm::library;
namespace mj = wsm::runtime::mj;

static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
#define CHECK_MSG(c, m) do { ++checks; if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c " -- " << m << "\n"; ++failures; } } while (0)

static mj::Value J(const std::string& s) { mj::Value v; mj::parse(s, v); return v; }
static const int64_t H = 3600LL * 1000, D = 24 * H;

// ---------------------------------------------------------------- pure parts

static void version_tests() {
    CHECK(vercmp("1.2", "1.10") < 0);
    CHECK(vercmp("1.10", "1.2") > 0);
    CHECK(vercmp("1.0", "1.0.0") == 0);
    CHECK(vercmp("1.0b1", "1.0") < 0);
    CHECK(vercmp("1.0", "1.0b1") > 0);
    CHECK(vercmp("2.0b2", "2.0b10") < 0);
    CHECK(vercmp("010", "9") > 0);
    CHECK(vercmp("", "") == 0);
    CHECK(vercmp("1.0.1", "1.0") > 0);
    CHECK(guest_arg("~/a b") == "\"$HOME\"/'a b'" && guest_arg("$HOME/x'y") == "\"$HOME\"/'x'\\''y'" && guest_arg("/a~/") == "'/a~/'");
    CHECK(version_ok("1.2.3-beta+4") && !version_ok("1 2") && !version_ok(std::string(41, '1')));
    CHECK(bundle_id_ok("com.example.App_2") && !bundle_id_ok("-x") && !bundle_id_ok("a b") && !bundle_id_ok(""));
    CHECK(folder_name_ok("Mac Apps") && folder_name_ok("") && !folder_name_ok("a/b") && !folder_name_ok("x.") && !folder_name_ok(".."));
    CHECK(time_ok("") && time_ok("03:30") && !time_ok("24:00") && !time_ok("3:30") && !time_ok("03:60"));
    CHECK(time_minutes("03:30") == 210 && time_minutes("") == -1);
    CHECK(updatable_source("cask:firefox") && updatable_source("sparkle:https://x/a.xml") && !updatable_source("file:C:\\a.dmg") && !updatable_source(""));
}

static void schedule_tests() {
    Store st;
    const int64_t now = 100 * D;
    CHECK(update_due(st, now, 600, true) == Due::Check);           // never checked, macOS runs
    CHECK(update_due(st, now, 600, false) == Due::No);             // never starts macOS by default
    st.last_check_ms = now - 2 * H;
    CHECK(update_due(st, now, 600, true) == Due::No);              // checked two hours ago
    st.last_check_ms = now - D + 30 * 60 * 1000;
    CHECK(update_due(st, now, 600, true) == Due::Check);           // 23.5 h ago: inside the hour of slack
    st.last_check_ms = now - D + 2 * H;
    CHECK(update_due(st, now, 600, true) == Due::No);
    st.settings.update_check = "weekly";
    st.last_check_ms = now - 3 * D;
    CHECK(update_due(st, now, 600, true) == Due::No);
    st.last_check_ms = now - 7 * D;
    CHECK(update_due(st, now, 600, true) == Due::Check);
    st.settings.update_check = "off";
    CHECK(update_due(st, now, 600, true) == Due::No);
    // At a time of day: not before it; macOS started only with start_vm, and only in the hour after it.
    st.settings.update_check = "daily"; st.last_check_ms = now - 2 * D; st.settings.update_time = "03:00";
    CHECK(update_due(st, now, 120, true) == Due::No);
    CHECK(update_due(st, now, 200, true) == Due::Check);
    CHECK(update_due(st, now, 200, false) == Due::No);
    st.settings.start_vm = true;
    CHECK(update_due(st, now, 200, false) == Due::CheckStartingMac);
    CHECK(update_due(st, now, 260, false) == Due::No);             // missed the hour: waits for macOS
    CHECK(update_due(st, now, 260, true) == Due::Check);
    st.settings.update_time = "";
    CHECK(update_due(st, now, 200, false) == Due::No);             // start_vm needs a time of day
}

static void settings_tests() {
    Settings s; std::string err;
    CHECK(patch_settings(J(R"({"update_policy":"auto","update_time":"04:15","start_vm":true})"), s, err));
    CHECK(s.update_policy == "auto" && s.update_time == "04:15" && s.start_vm && s.update_check == "daily");
    CHECK(!patch_settings(J(R"({"update_policy":"never","update_check":"weekly"})"), s, err) && s.update_check == "daily");   // all or nothing
    CHECK(err.find("update_policy") != std::string::npos);
    CHECK(!patch_settings(J(R"({"update_time":"25:00"})"), s, err));
    CHECK(!patch_settings(J(R"({"bogus":1})"), s, err));
    Integration in;
    CHECK(patch_integration(J(R"({"start_menu_folder":"My Mac","open_with":[".dmg",".dmg"],"context_menu":false})"), in, err));
    CHECK(in.start_menu_folder == "My Mac" && in.open_with.size() == 1 && !in.context_menu && in.desktop_shortcuts);
    CHECK(!patch_integration(J(R"({"open_with":[".exe"]})"), in, err) && in.open_with.size() == 1);
    CHECK(!patch_integration(J(R"({"start_menu_folder":"a\\b"})"), in, err));
    AppMeta m; CHECK(effective_policy(m, s) == "auto"); m.policy = "off"; CHECK(effective_policy(m, s) == "off");
}

static void parser_tests() {
    // What wsm-lib-update.sh prints (tests/guest/test-app-library.sh checks the script side).
    const UpdateOut u = parse_update("CURRENT 1.2.0 120\nLATEST 1.3.0 -\nUPDATE yes\nREASON a newer version is in the feed\n"
                                     "DOWNLOAD https://example.com/A.zip\nSTAGE Downloading\nSHA256 abc\nBACKUP /x/b\nSTAGE Replacing\n"
                                     "RESULT ok updated Example from 1.2.0 to 1.3.0\r\n");
    CHECK(u.current == "1.2.0" && u.current_build == "120" && u.latest == "1.3.0" && u.latest_build.empty());
    CHECK(u.update == "yes" && u.reason == "a newer version is in the feed" && u.download == "https://example.com/A.zip" && u.sha == "abc");
    CHECK(u.stages.size() == 2 && u.result == "ok" && u.message == "updated Example from 1.2.0 to 1.3.0");
    const UpdateOut n = parse_update("CURRENT - -\nLATEST - -\nUPDATE unknown\nRESULT fail no answer from the feed\n");
    CHECK(n.current.empty() && n.latest.empty() && n.update == "unknown" && n.result == "fail");
    CHECK(parse_update("").update == "unknown");

    const InspectResult r = parse_inspect("SHA256 " + std::string(64, 'a') + "\nKIND dmg\n"
                                          "ITEM\tapp\tcom.example.A\tExample\t1.2\t/Volumes/X/Example.app\t/tmp/i/0.png\n"
                                          "ITEM\tpkg\t-\tTools\t-\t/Volumes/X/Tools.pkg\t-\n"
                                          "ITEM\tbad\n");
    CHECK(r.sha256.size() == 64 && r.kind == "dmg" && r.items.size() == 2);
    CHECK(r.items[0].id == "com.example.A" && r.items[0].icon == "/tmp/i/0.png" && r.items[1].id.empty() && r.items[1].version.empty());

    const auto m = parse_meta("{\"path\":\"/Applications/A.app\",\"id\":\"com.a\",\"name\":\"A\",\"version\":\"1\",\"source\":\"cask:a\",\"team\":\"T1\"}\nnot json\n"
                              "{\"path\":\"/Applications/B.app\",\"id\":\"com.b\",\"feed\":\"https://b/appcast.xml\",\"source\":\"sparkle:https://b/appcast.xml\"}\n");
    CHECK(m.size() == 2 && m[0].source == "cask:a" && m[0].team == "T1" && m[1].feed == "https://b/appcast.xml");
}

static const LinkAction* find(const std::vector<LinkAction>& v, const std::string& op, const std::string& where, const std::string& file) {
    for (auto& a : v) if (a.op == op && a.where == where && a.file == file) return &a;
    return nullptr;
}

static void shortcut_tests() {
    CHECK(shortcut_file("Example: Pro?") == "Example_ Pro_.lnk");
    CHECK(shortcut_file(" .. ") == "Mac app.lnk");
    CHECK(shortcut_file(std::string(100, 'x')).size() == 84);
    Integration in;
    const std::vector<ShortcutApp> apps = {{"com.a", "Alpha", "a.ico"}, {"com.b", "Beta", "b.ico"}, {"com.n1", "Notes", "n1.ico"}, {"com.n2", "Notes", "n2.ico"}};
    // A fresh machine with the first version's top-level shortcuts: they move into the folder.
    auto plan = plan_shortcuts(apps, in, {{"top", "Alpha.lnk", "com.a", "a.ico", "Alpha"}, {"desktop", "Alpha.lnk", "com.a", "a.ico", "Alpha"}});
    CHECK(find(plan, "remove", "top", "Alpha.lnk"));
    CHECK(find(plan, "create", "folder", "Alpha.lnk") && find(plan, "create", "folder", "Beta.lnk"));
    CHECK(find(plan, "create", "folder", "Notes (com.n1).lnk") && find(plan, "create", "folder", "Notes (com.n2).lnk"));
    CHECK(!find(plan, "remove", "desktop", "Alpha.lnk"));
    CHECK(plan.size() == 5);
    // In sync: nothing to do.
    std::vector<OurLink> have = {{"folder", "Alpha.lnk", "com.a", "a.ico", "Alpha"}, {"folder", "Beta.lnk", "com.b", "b.ico", "Beta"},
                                 {"folder", "Notes (com.n1).lnk", "com.n1", "n1.ico", "Notes"}, {"folder", "Notes (com.n2).lnk", "com.n2", "n2.ico", "Notes"}};
    CHECK(plan_shortcuts(apps, in, have).empty());
    // Renamed app, new icon, removed app, a stranger's link of ours under a wrong name, Desktop icon of the removed app.
    const std::vector<ShortcutApp> apps2 = {{"com.a", "Alpha 2", "a.ico"}, {"com.b", "Beta", "b2.ico"}};
    have.push_back({"desktop", "Notes.lnk", "com.n1", "n1.ico", "Notes"});
    plan = plan_shortcuts(apps2, in, have);
    CHECK(find(plan, "remove", "folder", "Alpha.lnk") && find(plan, "create", "folder", "Alpha 2.lnk"));
    CHECK(find(plan, "update", "folder", "Beta.lnk") && find(plan, "update", "folder", "Beta.lnk")->icon == "b2.ico");
    CHECK(find(plan, "remove", "folder", "Notes (com.n1).lnk") && find(plan, "remove", "folder", "Notes (com.n2).lnk"));
    CHECK(find(plan, "remove", "desktop", "Notes.lnk"));
    // Folder renamed: the old one's links go, then the folder.
    plan = plan_shortcuts({{"com.a", "Alpha", "a.ico"}}, in, {{"old:Old Mac", "Alpha.lnk", "com.a", "a.ico", "Alpha"}});
    CHECK(find(plan, "remove", "old:Old Mac", "Alpha.lnk") && find(plan, "create", "folder", "Alpha.lnk") && find(plan, "remove-folder", "old:Old Mac", ""));
    // No folder: shortcuts at the top; Desktop icons off removes them all.
    in.start_menu_folder = ""; in.desktop_shortcuts = false;
    plan = plan_shortcuts({{"com.a", "Alpha", "a.ico"}}, in, {{"folder", "Alpha.lnk", "com.a", "a.ico", "Alpha"}, {"desktop", "Alpha.lnk", "com.a", "a.ico", "Alpha"}});
    CHECK(find(plan, "remove", "folder", "Alpha.lnk") && find(plan, "create", "top", "Alpha.lnk") && find(plan, "remove", "desktop", "Alpha.lnk"));
}

static void confirm_tests() {
    InspectResult r = parse_inspect("SHA256 x\nKIND dmg\nITEM\tapp\tcom.e.A\tAlpha\t2.0\t/V/Alpha.app\tC:\\i\\a.png\n");
    ConfirmView v = confirm_view(r, {}, "Alpha.dmg");
    CHECK(v.heading == "Install Alpha?" && v.lines.size() == 1 && v.lines[0] == "Alpha 2.0" && v.icon == "C:\\i\\a.png" && !v.already && v.open_id.empty());
    v = confirm_view(r, {{"com.e.A", "2.0"}}, "Alpha.dmg");
    CHECK(v.already && v.open_id == "com.e.A" && v.heading == "Alpha is already installed" && v.lines[0] == "Alpha 2.0 (installed)");
    v = confirm_view(r, {{"com.e.A", "1.9"}}, "Alpha.dmg");
    CHECK(!v.already && v.lines[0] == "Alpha 2.0 (updates 1.9)");
    v = confirm_view(r, {{"com.e.A", "2.1"}}, "Alpha.dmg");
    CHECK(v.lines[0] == "Alpha 2.0 (replaces 2.1)");
    r = parse_inspect("KIND dmg\nITEM\tapp\tcom.e.A\tAlpha\t2.0\t/V/Alpha.app\t-\nITEM\tpkg\t-\tAlpha Helper\t-\t/V/Helper.pkg\t-\n");
    v = confirm_view(r, {{"com.e.A", "2.0"}}, "Alpha.dmg");
    CHECK(!v.already && v.runs_package && v.heading == "Install 2 items from Alpha.dmg?" && v.lines[1] == "Alpha Helper (installer package)" && v.icon.empty());
}

static void registry_tests() {
    Integration in;
    auto ops = plan_registry(in, "C:\\WSM\\wsmlaunch.exe");
    auto has = [&](const std::string& op, const std::string& key, const std::string& name, const std::string& value) {
        for (auto& o : ops) if (o.op == op && o.key == key && o.name == name && (value.empty() || o.value == value)) return true;
        return false;
    };
    CHECK(has("set", "Software\\Classes\\SystemFileAssociations\\.dmg\\shell\\WSM.AddToWsm", "", "Add to WSM"));
    CHECK(has("set", "Software\\Classes\\SystemFileAssociations\\.mpkg\\shell\\WSM.AddToWsm\\command", "", "\"C:\\WSM\\wsmlaunch.exe\" --install \"%1\""));
    CHECK(has("set", "Software\\Classes\\Directory\\shell\\WSM.AddToWsm", "AppliesTo", "System.ItemNameDisplay:~>\".app\""));
    CHECK(has("set", "Software\\Classes\\.pkg", "", "WSM.MacPackage"));
    CHECK(has("set", "Software\\Classes\\WSM.MacAppBundle\\shell\\open\\command", "", ""));
    for (auto& o : ops) CHECK_MSG(o.key.rfind("Software\\Classes\\", 0) == 0, o.key);   // HKCU\Software\Classes only
    in.context_menu = false; in.open_with = {".dmg"};
    ops = plan_registry(in, "C:\\WSM\\wsmlaunch.exe");
    CHECK(has("delete-tree", "Software\\Classes\\Directory\\shell\\WSM.AddToWsm", "", ""));
    CHECK(has("unclaim", "Software\\Classes\\.pkg", "", "WSM.MacPackage") && has("set", "Software\\Classes\\.dmg", "", "WSM.MacDiskImage"));
    CHECK(!has("set", "Software\\Classes\\SystemFileAssociations\\.dmg\\shell\\WSM.AddToWsm", "", ""));
}

static void store_tests() {
    Store st;
    st.settings.update_policy = "auto"; st.settings.update_time = "02:00";
    st.integration.start_menu_folder = "Mac"; st.integration.open_with = {".pkg"};
    st.last_check_ms = 12345; st.shortcut_folder_made = "Mac";
    AppMeta& m = st.apps["com.a"];
    m.source = "sparkle:https://a/\"cast\".xml"; m.policy = "ask"; m.pin = "2.0"; m.update = "yes"; m.latest = "1.9"; m.notified = "1.9";
    for (int i = 0; i < 25; ++i) add_history(m, {i, "update", "1." + std::to_string(i), "", "ok", "line\nbreak"});
    CHECK(m.history.size() == 20 && m.history.front().at_ms == 5);
    for (int i = 0; i < 55; ++i) { InspectResult r; r.sha256 = std::string(63, 'a') + static_cast<char>('0' + i % 10) ; r.kind = "dmg"; remember_inspect(st, r); }
    CHECK(st.inspected.size() == 10);   // ten distinct checksums: the same one is kept once
    InspectResult r; r.sha256 = std::string(64, 'f'); r.kind = "pkg"; r.items.push_back({"pkg", "", "Tools", "", "/v/T.pkg", ""});
    remember_inspect(st, r);
    Store back;
    CHECK(load_store(store_json(st), back));
    CHECK(back.settings.update_policy == "auto" && back.settings.update_time == "02:00" && back.integration.start_menu_folder == "Mac");
    CHECK(back.integration.open_with == std::vector<std::string>{".pkg"} && back.last_check_ms == 12345 && back.shortcut_folder_made == "Mac");
    CHECK(back.apps.size() == 1 && back.apps["com.a"].source == m.source && back.apps["com.a"].pin == "2.0" && back.apps["com.a"].history.size() == 20);
    CHECK(back.apps["com.a"].history.back().message == "line\nbreak");
    CHECK(find_inspect(back, std::string(64, 'f')) && find_inspect(back, std::string(64, 'f'))->items.size() == 1);
    CHECK(store_json(back) == store_json(st));
    Store bad; bad.last_check_ms = 7;
    CHECK(!load_store("not json", bad) && bad.last_check_ms == 7);
    CHECK(load_store(R"({"apps":{"bad id":{},"com.x":{"policy":"sometimes"}},"settings":{"update_policy":"nope"}})", bad));
    CHECK(bad.apps.size() == 1 && bad.apps["com.x"].policy.empty() && bad.settings.update_policy == "ask");
}

// ---------------------------------------------------------------- the endpoints against a fake Host

struct FakeHost : Host {
    std::mutex mu;
    std::vector<RegApp> apps;
    bool running = true, can_start = true;
    int starts = 0;
    std::vector<std::string> commands;
    std::map<std::string, std::string> replies;   // first command containing the key -> output lines
    std::map<std::string, int> codes;
    std::vector<std::pair<std::string, std::string>> toasts;
    std::string saved;
    int changed = 0, integration = 0;
    std::map<std::string, std::string> versions;
    std::map<std::string, std::string> sha;   // windows path -> sha256
    uint64_t next_install = 100;
    InstallJob inst;
    std::vector<std::string> installs;
    int64_t now = 1000 * D;
    int minutes = 600;

    std::vector<RegApp> registry() override { std::lock_guard<std::mutex> l(mu); return apps; }
    void set_registry_version(const std::string& id, const std::string& v) override {
        std::lock_guard<std::mutex> l(mu); versions[id] = v; for (auto& a : apps) if (a.id == id) a.version = v;
    }
    bool mac_running() override { return running; }
    bool start_mac(std::string& err) override { ++starts; if (!can_start) { err = "no disk"; return false; } running = true; return true; }
    bool push_helpers(std::string&) override { return true; }
    int guest(const std::string& sh, const std::function<void(const std::string&)>& on_line, int) override {
        std::string out; int code = 0;
        {
            std::lock_guard<std::mutex> l(mu);
            commands.push_back(sh);
            for (auto& [k, v] : replies) if (sh.find(k) != std::string::npos) { out = v; code = codes.count(k) ? codes[k] : 0; break; }
        }
        size_t p = 0;
        while (p < out.size()) { size_t e = out.find('\n', p); if (e == std::string::npos) e = out.size(); on_line(out.substr(p, e - p)); p = e + 1; }
        return code;
    }
    bool stage_file(const std::string& w, std::string& g, std::string&) override {
        g = "$HOME/Windows/" + w.substr(0, 1) + "/" + w.substr(3);
        for (auto& c : g) if (c == '\\') c = '/';
        return true;
    }
    bool fetch_icon(const std::string&, const std::string&) override { return true; }
    std::string icon_cache_path(const std::string& s, size_t i) override { return "C:\\icons\\" + s.substr(0, 8) + "-" + std::to_string(i) + ".png"; }
    std::string sha256_file(const std::string& w) override { return sha.count(w) ? sha[w] : ""; }
    bool file_exists(const std::string& w) override { return sha.count(w) > 0; }
    uint64_t install_file(const std::string& w, bool, std::string&) override { return start_install("file:" + w); }
    uint64_t install_builtin(const std::string& g, std::string&) override { return start_install("builtin:" + g); }
    uint64_t start_install(const std::string& what) {
        std::lock_guard<std::mutex> l(mu);
        installs.push_back(what);
        inst = {next_install++, true, true, "", "Done", 100, {}};
        const std::string name = what.substr(what.find_last_of("/\\") + 1);
        inst.ids.push_back("com.example." + name.substr(0, name.find('.')));
        return inst.job;
    }
    InstallJob install_status() override { std::lock_guard<std::mutex> l(mu); return inst; }
    void apps_changed() override { ++changed; }
    void integration_changed() override { ++integration; }
    void notify(const std::string& t, const std::string& b) override { std::lock_guard<std::mutex> l(mu); toasts.push_back({t, b}); }
    bool save(const std::string& j) override { std::lock_guard<std::mutex> l(mu); saved = j; return true; }
    int64_t now_ms() override { return now; }
    int local_minutes() override { return minutes; }
    void sleep_ms(int) override {}
    std::string all_commands() { std::lock_guard<std::mutex> l(mu); std::string o; for (auto& c : commands) o += c + "\n"; return o; }
};

struct Resp { int code = 0; std::string body; mj::Value v; };
static Resp call(Library& lib, const std::string& method, const std::string& path, const std::string& body = "") {
    Resp r;
    const auto q = path.find('?');
    const bool handled = lib.handle(method, path.substr(0, q), q == std::string::npos ? "" : path.substr(q + 1), body, r.code, r.body);
    if (!handled) r.code = -1;
    mj::parse(r.body, r.v);
    return r;
}
static Resp finish(Library& lib, const Resp& started, const std::string& poll = "/api/library/job") {
    lib.wait_idle();
    return call(lib, "GET", poll + "?id=" + std::to_string(static_cast<long long>(started.v.num("job", 0))));
}

static void api_tests() {
    FakeHost h;
    h.apps = {{"com.a", "Alpha", "1.0", "/Applications/Alpha.app", ""}, {"com.b", "Beta", "2.0", "/Applications/Beta.app", ""},
              {"com.apple.Safari", "Safari", "19", "/Applications/Safari.app", ""}};
    h.replies["wsm-lib-meta.sh"] =
        "{\"path\":\"/Applications/Alpha.app\",\"id\":\"com.a\",\"source\":\"cask:alpha\",\"team\":\"TA\"}\n"
        "{\"path\":\"/Applications/Beta.app\",\"id\":\"com.b\",\"source\":\"sparkle:https://b/cast.xml\"}\n"
        "{\"path\":\"/Applications/Safari.app\",\"id\":\"com.apple.Safari\",\"source\":\"\"}\n";
    h.replies["'check' '--app' '/Applications/Alpha.app'"] = "CURRENT 1.0 -\nLATEST 1.1 -\nUPDATE yes\nRESULT ok\n";
    h.replies["'check' '--app' '/Applications/Beta.app'"] = "CURRENT 2.0.1 -\nLATEST 2.0.1 -\nUPDATE no\nREASON up to date\nRESULT nothing up to date\n";
    h.replies["'apply' '--app' '/Applications/Alpha.app'"] = "CURRENT 1.0 -\nLATEST 1.1 -\nUPDATE yes\nSTAGE Quitting Alpha\nRESULT ok updated Alpha from 1.0 to 1.1\n";
    h.replies["'rollback' '--app' '/Applications/Alpha.app'"] = "RESULT ok put back Alpha 1.0\n";
    Library lib(h);

    CHECK(call(lib, "GET", "/api/apps").code == -1);   // not ours
    Resp r = call(lib, "GET", "/api/library");
    CHECK(r.code == 200 && r.v.boolean("ok", false) && r.v.get("apps") && r.v.get("apps")->a.size() == 3);
    CHECK(r.v.get("settings") && r.v.get("settings")->str("update_policy") == "ask");

    // Settings and integration: validated, saved, and the integration hook runs.
    CHECK(call(lib, "POST", "/api/library/settings", R"({"update_policy":"sometimes"})").code == 400);
    r = call(lib, "POST", "/api/library/settings", R"({"update_check":"weekly"})");
    CHECK(r.code == 200 && r.v.get("settings")->str("update_check") == "weekly" && h.saved.find("\"weekly\"") != std::string::npos);
    CHECK(call(lib, "POST", "/api/library/settings", R"({"update_check":"daily"})").code == 200);
    CHECK(call(lib, "GET", "/api/settings/integration").v.str("start_menu_folder") == "Mac Apps");
    r = call(lib, "POST", "/api/settings/integration", R"({"start_menu_folder":"Mac"})");
    CHECK(r.code == 200 && r.v.str("start_menu_folder") == "Mac" && h.integration == 1);
    CHECK(call(lib, "POST", "/api/settings/integration", R"({"start_menu_folder":"a|b"})").code == 400 && h.integration == 1);
    CHECK(call(lib, "DELETE", "/api/settings/integration").code == 405);

    // A check: sources found from the bundles, one update found ("ask": one toast, not repeated), versions refreshed.
    r = call(lib, "POST", "/api/library/check", "{}");
    CHECK(r.code == 200 && r.v.num("job", 0) > 0);
    Resp j = finish(lib, r);
    CHECK_MSG(j.v.boolean("done", false) && j.v.boolean("ok", false) && j.v.num("available", -1) == 1, j.body);
    r = call(lib, "GET", "/api/library");
    const mj::Value* a0 = &r.v.get("apps")->a[0];
    CHECK(a0->str("source") == "cask:alpha" && a0->boolean("update_available", false) && a0->str("latest") == "1.1" && a0->boolean("updatable", false));
    CHECK(r.v.num("updates_available", 0) == 1);
    CHECK(r.v.get("apps")->a[2].str("source").empty() && !r.v.get("apps")->a[2].boolean("updatable", true));
    CHECK(h.versions["com.b"] == "2.0.1");   // the registry learns the real version
    CHECK(h.toasts.size() == 1 && h.toasts[0].first == "Alpha 1.1 is available");
    CHECK(h.all_commands().find("'check' '--app' '/Applications/Safari.app'") == std::string::npos);   // no source: not checked
    j = finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    CHECK(j.v.boolean("ok", false) && h.toasts.size() == 1);

    // Update one, then roll it back; history and the registry follow.
    j = finish(lib, call(lib, "POST", "/api/library/update", R"({"id":"com.a"})"));
    CHECK_MSG(j.v.boolean("ok", false) && j.v.num("updated", 0) == 1, j.body);
    CHECK(h.versions["com.a"] == "1.1" && h.changed >= 1);
    CHECK(h.toasts.back().first == "Alpha was updated");
    r = call(lib, "GET", "/api/library/history?id=com.a");
    CHECK(r.v.get("history") && r.v.get("history")->a.size() == 1 && r.v.get("history")->a[0].str("to") == "1.1");
    CHECK(call(lib, "GET", "/api/library").v.get("apps")->a[0].boolean("rollback", false));
    j = finish(lib, call(lib, "POST", "/api/library/rollback", R"({"id":"com.a"})"));
    CHECK_MSG(j.v.boolean("ok", false), j.body);
    CHECK(h.versions["com.a"] == "1.0");
    CHECK(call(lib, "GET", "/api/library/history?id=com.a").v.get("history")->a.size() == 2);
    CHECK(call(lib, "POST", "/api/library/update", R"({"all":true})").code == 409);   // nothing pending now
    CHECK(call(lib, "POST", "/api/library/update", R"({"id":"bad id"})").code == 400);

    // A failed update keeps the app and reports why.
    h.replies["'apply' '--app' '/Applications/Alpha.app'"] = "CURRENT 1.0 -\nLATEST 1.1 -\nUPDATE yes\nRESULT fail the download is not signed by the same developer; Alpha 1.0 was kept\n";
    j = finish(lib, call(lib, "POST", "/api/library/update", R"({"id":"com.a"})"));
    CHECK(!j.v.boolean("ok", true) && j.v.str("error").find("same developer") != std::string::npos);
    CHECK(h.toasts.back().first == "Alpha was not updated");

    // Policies: per app, validated; "off" stops checks for that app.
    CHECK(call(lib, "POST", "/api/library/policy", R"({"id":"com.a","policy":"never"})").code == 400);
    CHECK(call(lib, "POST", "/api/library/policy", R"({"id":"com.a","policy":"off","pin":"1.5"})").code == 200);
    r = call(lib, "GET", "/api/library");
    CHECK(r.v.get("apps")->a[0].str("policy") == "off" && r.v.get("apps")->a[0].str("pin") == "1.5" && r.v.get("apps")->a[0].str("effective_policy") == "off");
    const size_t before = h.commands.size();
    finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    {
        std::lock_guard<std::mutex> l(h.mu);
        bool alpha = false;
        for (size_t i = before; i < h.commands.size(); ++i) if (h.commands[i].find("Alpha.app") != std::string::npos) alpha = true;
        CHECK(!alpha);
    }

    // "auto": the check updates by itself. A pin goes along to the guest.
    CHECK(call(lib, "POST", "/api/library/policy", R"({"id":"com.b","policy":"auto","pin":"3.0"})").code == 200);
    h.replies["'check' '--app' '/Applications/Beta.app'"] = "CURRENT 2.0.1 -\nLATEST 2.5 -\nUPDATE yes\nRESULT ok\n";
    h.replies["'apply' '--app' '/Applications/Beta.app'"] = "RESULT ok updated Beta from 2.0.1 to 2.5\n";
    j = finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    CHECK(j.v.boolean("ok", false) && h.versions["com.b"] == "2.5");
    CHECK(h.all_commands().find("'--pin' '3.0'") != std::string::npos);

    // A download URL: a changed file is offered; once opened (even when it held nothing newer) it is not offered again.
    h.apps.push_back({"com.u", "Ufo", "1.0", "/Applications/Ufo.app", ""});
    CHECK(call(lib, "POST", "/api/library/install", R"({"source":"cask:x","id":"bad id"})").code == 400);
    lib.note_source("com.u", "url:https://example.com/Ufo.zip", "ask");
    h.replies["'check' '--app' '/Applications/Ufo.app'"] = "CURRENT 1.0 -\nLATEST - -\nUPDATE unknown\nSHA256 " + std::string(64, '1') + "\nREASON the download changed\n";
    h.replies["'apply' '--app' '/Applications/Ufo.app'"] = "SHA256 " + std::string(64, '1') + "\nRESULT nothing the download holds no newer version of Ufo\n";
    finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    r = call(lib, "GET", "/api/library");
    const mj::Value* ufo = nullptr;
    for (auto& x : r.v.get("apps")->a) if (x.str("id") == "com.u") ufo = &x;
    CHECK(ufo && ufo->boolean("update_available", false) && ufo->str("latest") == "a new download");
    CHECK(std::any_of(h.toasts.begin(), h.toasts.end(), [](auto& t) { return t.first == "A new download of Ufo is available"; }));
    j = finish(lib, call(lib, "POST", "/api/library/update", R"({"id":"com.u"})"));
    CHECK(h.saved.find(std::string(64, '1')) != std::string::npos);
    CHECK(h.all_commands().find("'--sha' '" + std::string(64, '1') + "'") == std::string::npos);
    finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    CHECK(h.all_commands().find("'--sha' '" + std::string(64, '1') + "'") != std::string::npos);
    h.replies["'check' '--app' '/Applications/Ufo.app'"] = "CURRENT 1.0 -\nLATEST - -\nUPDATE no\nSHA256 " + std::string(64, '1') + "\nREASON the download has not changed\n";
    finish(lib, call(lib, "POST", "/api/library/check", "{}"));
    r = call(lib, "GET", "/api/library");
    for (auto& x : r.v.get("apps")->a) if (x.str("id") == "com.u") CHECK(!x.boolean("update_available", true));
    h.apps.pop_back();

    // The timer: nothing while checked recently; macOS is never started unless the settings say so.
    h.running = false;
    lib.tick(); lib.wait_idle();
    CHECK(h.starts == 0);
    h.now += 2 * D;
    lib.tick(); lib.wait_idle();
    CHECK(h.starts == 0);
    CHECK(call(lib, "POST", "/api/library/settings", R"({"update_time":"03:00","start_vm":true})").code == 200);
    h.minutes = 3 * 60 + 10;
    lib.tick(); lib.wait_idle();
    CHECK(h.starts == 1 && h.running);
    lib.tick(); lib.wait_idle();
    CHECK(h.starts == 1);   // checked: not again today

    // Inspect: the first time through macOS, then from the cache by checksum, without macOS.
    const std::string dmg = "C:\\Users\\me\\Downloads\\Gamma.dmg", sum = std::string(64, 'c');
    h.sha[dmg] = sum;
    h.replies["wsm-lib-inspect.sh"] = "SHA256 " + sum + "\nKIND dmg\nITEM\tapp\tcom.example.Gamma\tGamma\t3.0\t/Volumes/G/Gamma.app\t/tmp/0.png\n";
    CHECK(call(lib, "POST", "/api/library/inspect", R"({"path":"C:\\nope.dmg"})").code == 404);
    r = call(lib, "POST", "/api/library/inspect", "{\"path\":" + mj::quote(dmg) + "}");
    CHECK(r.code == 200 && r.v.num("job", 0) > 0);
    j = finish(lib, r, "/api/library/inspect/job");
    CHECK_MSG(j.v.boolean("ok", false) && j.v.get("items") && j.v.get("items")->a.size() == 1, j.body);
    CHECK(j.v.get("items")->a[0].str("icon") == "C:\\icons\\cccccccc-0.png" && !j.v.boolean("cached", true));
    CHECK(h.all_commands().find("\"$HOME\"/'Windows/C/Users/me/Downloads/Gamma.dmg' \"$HOME\"/'Library/Caches/WSM/icons/inspect'") != std::string::npos);
    h.running = false;
    r = call(lib, "POST", "/api/library/inspect", "{\"path\":" + mj::quote(dmg) + "}");
    CHECK(r.code == 200 && r.v.boolean("cached", false) && r.v.boolean("done", false) && r.v.get("items")->a[0].str("name") == "Gamma");
    h.running = true;
    h.replies["wsm-lib-inspect.sh"] = "ERROR the disk image could not be opened\n";
    h.codes["wsm-lib-inspect.sh"] = 1;
    h.sha["C:\\x\\Broken.dmg"] = std::string(64, 'd');
    j = finish(lib, call(lib, "POST", "/api/library/inspect", R"({"path":"C:\\x\\Broken.dmg"})"), "/api/library/inspect/job");
    CHECK(!j.v.boolean("ok", true) && j.v.str("error") == "the disk image could not be opened");

    // Install: a file goes through the installer; the source and policy are remembered for builtin/cask sources.
    j = finish(lib, call(lib, "POST", "/api/library/install", "{\"source\":" + mj::quote("file:" + dmg) + "}"));
    CHECK_MSG(j.v.boolean("ok", false) && h.installs.back() == "file:" + dmg, j.body);
    CHECK(j.v.get("ids") && j.v.get("ids")->a[0].s == "com.example.Gamma");
    CHECK(call(lib, "POST", "/api/library/install", R"({"source":"ftp:x"})").code == 400);
    // cask: brew in macOS, then the new /Applications bundle is added like a built-in app.
    h.replies["ls -1d /Applications/*.app"] = "/Applications/Alpha.app\n";
    h.replies["brew install --cask 'delta'"] = "STAGE Downloading\n";
    // The new app is found by its id (mdfind), so a reinstall counts too.
    h.replies["mdfind"] = "/Applications/Delta.app\n";
    j = finish(lib, call(lib, "POST", "/api/library/install", R"({"source":"cask:delta","id":"com.example.Delta","policy":"auto"})"));
    CHECK_MSG(j.v.boolean("ok", false), j.body);
    CHECK(h.installs.back() == "builtin:/Applications/Delta.app");
    CHECK(h.saved.find("\"com.example.Delta\":{\"source\":\"cask:delta\",\"policy\":\"auto\"") != std::string::npos);
    // The installed app is not the one asked for.
    h.replies["mdfind"] = "";
    h.replies["ls -1d /Applications/*.app"] = "";
    j = finish(lib, call(lib, "POST", "/api/library/install", R"({"source":"cask:epsilon","id":"com.example.Epsilon"})"));
    CHECK(!j.v.boolean("ok", true) && j.v.str("error").find("no new app") != std::string::npos);
    h.codes["brew install --cask 'zeta'"] = 1;
    h.replies["brew install --cask 'zeta'"] = "Error: Cask 'zeta' is unavailable\n";
    j = finish(lib, call(lib, "POST", "/api/library/install", R"({"source":"cask:zeta"})"));
    CHECK(!j.v.boolean("ok", true) && j.v.str("error").find("unavailable") != std::string::npos);
    CHECK(h.all_commands().find("HOMEBREW_NO_AUTO_UPDATE=1 brew install --cask 'zeta'") != std::string::npos);

    // [guest] from wsm.toml: check answers per op; apply decodes the messages.
    h.replies["wsm-guest-config.sh check"] = "RESULT 0 ok " + wsm::runtime::guest_command_base64("already there") + "\nRESULT 1 need " +
                                             wsm::runtime::guest_command_base64("not installed") + "\n";
    r = call(lib, "POST", "/api/guest/config", R"({"mode":"check","ops":["FORMULA wget","DEFAULTS x"]})");
    j = finish(lib, r, "/api/guest/config/job");
    CHECK_MSG(j.v.boolean("ok", false) && j.v.get("results") && j.v.get("results")->a.size() == 2, j.body);
    CHECK(j.v.get("results")->a[0].str("state") == "ok" && j.v.get("results")->a[1].str("message") == "not installed");
    h.replies["wsm-guest-config.sh apply"] = "STAGE Installing wget\nRESULT 0 ok b2s=\nRESULT 1 fail " + wsm::runtime::guest_command_base64("defaults said no") + "\n";
    j = finish(lib, call(lib, "POST", "/api/guest/config", R"({"mode":"apply","ops":["FORMULA wget","DEFAULTS x"]})"), "/api/guest/config/job");
    CHECK(!j.v.boolean("ok", true) && j.v.str("error") == "defaults said no");
    CHECK(call(lib, "POST", "/api/guest/config", R"({"mode":"apply","ops":["a\nb"]})").code == 400);
    CHECK(call(lib, "POST", "/api/guest/config", R"({"mode":"run","ops":["a"]})").code == 400);
    h.running = false;
    CHECK(call(lib, "POST", "/api/guest/config", R"({"mode":"check","ops":["a"]})").code == 409);
    h.can_start = false;
    j = finish(lib, call(lib, "POST", "/api/guest/config", R"({"mode":"apply","ops":["a"],"start_vm":true})"), "/api/guest/config/job");
    CHECK(!j.v.boolean("ok", true) && j.v.str("error").find("no disk") != std::string::npos);
    j = finish(lib, call(lib, "POST", "/api/guest/config", R"({"mode":"apply","ops":["a"]})"), "/api/guest/config/job");
    CHECK(j.v.str("error") == "macOS is not running");
    CHECK(call(lib, "GET", "/api/library/job?id=99999").v.str("error") == "no such job");
}

// The payload's wsmg runs the scripts when it has them (docs/guest-bundle.md); the pushed copy otherwise.
static void wsmg_tests() {
    const std::string u = helper("wsm-lib-update.sh", {"check", "--app", "/Applications/A B.app"});
    CHECK(u.find("grep -qx lib-update; then \"$W\" lib-update 'check' '--app' '/Applications/A B.app'; else sh ~/Library/Caches/WSM/lib/wsm-lib-update.sh 'check'") != std::string::npos);
    CHECK(u.front() == '{' && u.back() == '}');
    CHECK(helper("wsm-lib-inspect.sh", {}).find("\"$W\" lib-inspect;") != std::string::npos);
    CHECK(helper("wsm-install.sh", {"x"}) == "sh ~/Library/Caches/WSM/lib/wsm-install.sh 'x'");
    CHECK(prefer_wsmg("config", "wsm-guest-config.sh", " apply").find("\"$W\" config apply; else sh ~/Library/Caches/WSM/lib/wsm-guest-config.sh apply; fi; }") != std::string::npos);
}

// The Mac's switches from Windows (docs/wsm-menu.md): GET/POST /api/guest/settings.
static const char* kGuestSettingsJson =
    R"J({"settings":[{"id":"notifications","kind":"toggle","title":"Mac notifications on Windows","detail":"d1","value":"on","choices":[]},)J"
    R"J({"id":"notify-content","kind":"choice","title":"What notifications show","detail":"d2","value":"full","choices":["full","title","none","Bad Choice"]},)J"
    R"J({"id":"links","kind":"toggle","title":"Open links on Windows","detail":"","value":"","choices":[]},)J"
    R"J({"id":"Bad ID","kind":"toggle","title":"x","detail":"","value":"on","choices":[]},)J"
    R"J({"id":"weird","kind":"slider","title":"x","detail":"","value":"on","choices":[]},)J"
    R"J({"id":"nochoice","kind":"choice","title":"x","detail":"","value":"a","choices":[]}],)J"
    R"J("actions":[{"id":"restart-helpers","title":"Restart WSM helpers","detail":"d3"},{"id":"doctor","title":"Check WSM","detail":"d4","extra":1},{"id":"$(reboot)","title":"x"}]})J";

static void guest_settings_tests() {
    namespace gs = wsm::runtime::guest_settings;
    CHECK(gs::valid_word("notify-content") && gs::valid_word("a1") && !gs::valid_word("") && !gs::valid_word("1a") &&
          !gs::valid_word("On") && !gs::valid_word("a b") && !gs::valid_word("a;b") && !gs::valid_word(std::string(33, 'a')) &&
          !gs::valid_word("-a") && gs::valid_word(std::string(32, 'a')));
    CHECK(gs::set_command("links", "on").find("\"$W\" settings set 'links' 'on'") != std::string::npos);
    CHECK(gs::run_command("doctor").find("\"$W\" settings run 'doctor'") != std::string::npos);
    CHECK(gs::read_command().find("grep -qx settings || exit 198") != std::string::npos && gs::read_command().find("exit 199") != std::string::npos);
    CHECK(gs::last_line("a\nwsmg: settings: unknown setting 'x'\n\n") == "settings: unknown setting 'x'");
    CHECK(gs::status_for(gs::kNoWsmg) == 409 && gs::status_for(2) == 400 && gs::status_for(-1) == 504 && gs::status_for(1) == 500);
    CHECK(gs::error_for(gs::kOldWsmg, "").find("too old") != std::string::npos && gs::error_for(3, "").find("not available") != std::string::npos);

    std::string view, err;
    CHECK(gs::sanitize(kGuestSettingsJson, view, err));
    mj::Value v;
    CHECK(mj::parse(view, v) && v.is_obj());
    const mj::Value* st = v.get("settings");
    CHECK(st && st->is_arr() && st->a.size() == 3);                       // bad id, unknown kind, choice without choices: dropped
    if (st && st->a.size() == 3) {
        CHECK(st->a[0].str("id") == "notifications" && st->a[0].str("value") == "on" && st->a[0].str("detail") == "d1");
        const mj::Value* ch = st->a[1].get("choices");
        CHECK(ch && ch->a.size() == 3);                                   // "Bad Choice" dropped
        CHECK(st->a[2].str("value") == "unavailable");                   // empty value
    }
    const mj::Value* ac = v.get("actions");
    CHECK(ac && ac->a.size() == 2 && ac->a[1].str("id") == "doctor" && !ac->a[1].get("extra"));
    CHECK(!gs::sanitize("not json", view, err) && !gs::sanitize("{\"actions\":[]}", view, err) && !err.empty());
    std::string big = "{\"settings\":[{\"id\":\"a\",\"kind\":\"toggle\",\"title\":\"" + std::string(5000, 'x') + "\",\"value\":\"on\"}]}";
    CHECK(gs::sanitize(big, view, err) && view.size() < 1000);

    // The endpoint against the fake Host.
    FakeHost h;
    h.replies["settings --json"] = kGuestSettingsJson;
    h.replies["settings set"] = "wsmg: notifications on";
    h.replies["settings run"] = "ok   version\nwarn agents: notify is off";
    Library lib(h);
    Resp r = call(lib, "GET", "/api/guest/settings");
    CHECK(r.code == 200 && r.v.boolean("ok", false) && r.v.get("settings") && r.v.get("settings")->a.size() == 3 && !r.v.get("output"));
    const size_t before = h.commands.size();
    r = call(lib, "POST", "/api/guest/settings", R"({"id":"notify-content","value":"title"})");
    CHECK(r.code == 200 && r.v.get("settings") && r.v.get("output"));
    CHECK(h.commands.size() == before + 2 && h.commands[before].find("settings set 'notify-content' 'title'") != std::string::npos &&
          h.commands[before + 1].find("settings --json") != std::string::npos);   // the change, then a fresh list
    r = call(lib, "POST", "/api/guest/settings", R"({"action":"doctor"})");
    CHECK(r.code == 200 && r.v.str("output").find("warn agents") != std::string::npos);
    const size_t n = h.commands.size();
    CHECK(call(lib, "POST", "/api/guest/settings", R"({"id":"links","value":"on; reboot"})").code == 400);
    CHECK(call(lib, "POST", "/api/guest/settings", R"({"id":"links'","value":"on"})").code == 400);
    CHECK(call(lib, "POST", "/api/guest/settings", R"({"action":"doctor","id":"links"})").code == 400);
    CHECK(call(lib, "POST", "/api/guest/settings", R"({"id":"links"})").code == 400);
    CHECK(call(lib, "POST", "/api/guest/settings", "nope").code == 400);
    CHECK(call(lib, "DELETE", "/api/guest/settings").code == 405);
    CHECK(h.commands.size() == n);                                         // nothing refused reached macOS
    h.codes["settings set"] = 2;
    h.replies["settings set"] = "wsmg: settings: unknown setting 'nope'";
    r = call(lib, "POST", "/api/guest/settings", R"({"id":"nope","value":"on"})");
    CHECK(r.code == 400 && r.v.str("error") == "settings: unknown setting 'nope'");
    h.codes["settings --json"] = gs::kNoWsmg;
    r = call(lib, "GET", "/api/guest/settings");
    CHECK(r.code == 409 && r.v.str("error").find("not installed") != std::string::npos);
    h.codes.erase("settings --json");
    h.replies["settings --json"] = "garbage";
    CHECK(call(lib, "GET", "/api/guest/settings").code == 500);
    h.running = false;
    const size_t m = h.commands.size();
    CHECK(call(lib, "GET", "/api/guest/settings").code == 409 && call(lib, "POST", "/api/guest/settings", R"({"action":"doctor"})").code == 409);
    CHECK(h.commands.size() == m);
}

#ifndef _WIN32
// The commands run for real against a fake ~/bin/wsmg.
static int sh_rc(const std::string& home, const std::string& script, std::string& out) {
    const std::string f = home + "/cmd.sh";
    { std::ofstream(f) << script; }
    FILE* p = popen(("HOME='" + home + "' /bin/sh '" + f + "' 2>&1").c_str(), "r");
    out.clear();
    if (!p) return -1;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) out += buf;
    const int st = pclose(p);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static void guest_settings_shell_tests() {
    namespace gs = wsm::runtime::guest_settings;
    char tmpl[] = "/tmp/wsm-gs.XXXXXX";
    const char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d) return;
    const std::string home = d;
    std::string out;
    CHECK(sh_rc(home, gs::read_command(), out) == gs::kNoWsmg);
    mkdir((home + "/bin").c_str(), 0755);
    const std::string w = home + "/bin/wsmg";
    { std::ofstream(w) << "#!/bin/sh\n[ \"$1\" = commands ] && { echo install; exit 0; }\nexit 9\n"; }
    chmod(w.c_str(), 0755);
    CHECK(sh_rc(home, gs::read_command(), out) == gs::kOldWsmg);
    { std::ofstream(w) << "#!/bin/sh\n[ \"$1\" = commands ] && { printf 'install\\nsettings\\n'; exit 0; }\nprintf '%s|' \"$@\"\n[ \"$3\" = bad ] && exit 2\nexit 0\n"; }
    CHECK(sh_rc(home, gs::read_command(), out) == 0 && out == "settings|--json|");
    CHECK(sh_rc(home, gs::set_command("notify-content", "title"), out) == 0 && out == "settings|set|notify-content|title|");
    CHECK(sh_rc(home, gs::run_command("doctor"), out) == 0 && out == "settings|run|doctor|");
    CHECK(sh_rc(home, gs::set_command("bad", "on"), out) == 2);
    if (std::system(("rm -rf '" + home + "'").c_str()) != 0) std::cerr << "note: left " << home << "\n";
}
#endif

int main() {
    wsmg_tests();
    guest_settings_tests();
#ifndef _WIN32
    guest_settings_shell_tests();
#endif
    version_tests();
    schedule_tests();
    settings_tests();
    parser_tests();
    shortcut_tests();
    registry_tests();
    confirm_tests();
    store_tests();
    api_tests();
    std::cout << (checks - failures) << "/" << checks << " checks passed\n";
    return failures ? 1 : 0;
}
