// Running-apps mirroring, host model (src/wsm-runtime/include/wsm/mac_apps_model.hpp). Pure: runs anywhere.
#include "wsm/mac_apps_model.hpp"
#include <iostream>
#include <sstream>
using namespace wsm::runtime;
using namespace wsm::runtime::macapps;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string b64(const std::string& s) { return nt::b64_encode_str(s); }

// The exact text the guest's wsm_apps_json produces (tests/guest/test_apps.c), shared contract.
static const char* kGuestJson =
    "{\"v\":1,\"apps\":["
    "{\"bundle\":\"com.apple.mail\",\"name\":\"mail\",\"pid\":20,\"policy\":\"regular\",\"hidden\":true,\"active\":false,\"windows\":-1,\"badge\":\"\",\"icon\":\"\",\"path\":\"\"},"
    "{\"bundle\":\"com.apple.Safari\",\"name\":\"Safari\",\"pid\":12,\"policy\":\"regular\",\"hidden\":false,\"active\":true,\"windows\":2,\"badge\":\"3\",\"icon\":\"/c/s.png\",\"path\":\"/Applications/Safari.app\"},"
    "{\"bundle\":\"com.menu.only\",\"name\":\"Bartender \\\"5\\\"\",\"pid\":30,\"policy\":\"accessory\",\"hidden\":false,\"active\":false,\"windows\":0,\"badge\":\"\",\"icon\":\"\",\"path\":\"\"},"
    "{\"bundle\":\"com.z.bg\",\"name\":\"Zeta Helper\",\"pid\":40,\"policy\":\"prohibited\",\"hidden\":false,\"active\":false,\"windows\":0,\"badge\":\"\",\"icon\":\"\",\"path\":\"/Applications/Z.app\"}]}";

int main() {
    const int64_t t = 1700000000000LL;
    // Parsing.
    {
        std::vector<MacApp> v; std::string err;
        CHECK(parse_apps(b64(kGuestJson), v, err));
        CHECK(v.size() == 4);
        CHECK(v[1].bundle == "com.apple.Safari" && v[1].badge == "3" && v[1].active && v[1].mac_windows == 2 && v[1].pid == 12);
        CHECK(v[0].hidden && v[0].mac_windows == -1);
        CHECK(v[2].policy == Policy::Accessory && v[2].name == "Bartender \"5\"");
        CHECK(v[3].policy == Policy::Prohibited);
        CHECK(!parse_apps("!!!", v, err) && err == "bad base64");
        CHECK(!parse_apps(b64("[1]"), v, err));
        CHECK(!parse_apps(b64("{\"v\":2,\"apps\":[]}"), v, err) && err == "unknown version");
        // Hostile entries are skipped.
        CHECK(parse_apps(b64("{\"v\":1,\"apps\":[{\"bundle\":\"x; rm -rf /\",\"pid\":1},{\"bundle\":\"ok.app\",\"pid\":-4},"
                             "{\"bundle\":\"ok.app\",\"pid\":7,\"name\":\"" + std::string(5000, 'n') + "\"},7]}"), v, err));
        CHECK(v.size() == 1 && v[0].name.size() == kMaxText);
    }
    // Menu bar.
    {
        MenuBar m; std::string err;
        std::string j = "{\"v\":1,\"bundle\":\"com.apple.TextEdit\",\"name\":\"TextEdit\",\"pid\":77,\"ax\":true,\"items\":["
                        "{\"title\":\"File\",\"enabled\":true,\"items\":[{\"title\":\"New\",\"enabled\":true,\"key\":\"N\",\"mods\":1},"
                        "{\"title\":\"\",\"enabled\":false,\"separator\":true}]}],\"truncated\":true}";
        CHECK(parse_menu(b64(j), m, err));
        CHECK(m.ax && m.truncated && m.pid == 77 && m.items.size() == 1 && m.items[0].items.size() == 2);
        CHECK(m.items[0].items[0].key == "N" && m.items[0].items[0].mods == 1 && m.items[0].items[1].separator);
        CHECK(!parse_menu(b64("{\"v\":1,\"bundle\":\"bad bundle\"}"), m, err));
        CHECK(parse_menu(b64("{\"v\":1,\"bundle\":\"\",\"ax\":false,\"items\":[]}"), m, err) && !m.ax);
        // Deeply nested hostile input stays bounded.
        std::string deep = "{\"v\":1,\"items\":";
        for (int i = 0; i < 12; ++i) deep += "[{\"title\":\"x\",\"items\":";
        deep += "[]";
        for (int i = 0; i < 12; ++i) deep += "}]";
        deep += "}";
        CHECK(parse_menu(b64(deep), m, err));
        int depth = 0; const MenuItem* p = m.items.empty() ? nullptr : &m.items[0];
        while (p) { ++depth; p = p->items.empty() ? nullptr : &p->items[0]; }
        CHECK(depth <= 4);
    }
    // Commands.
    {
        CHECK(command_line(Verb::Activate, "com.apple.Safari") == "ACTIVATE com.apple.Safari");
        CHECK(command_line(Verb::Quit, "com.apple.Safari") == "QUIT com.apple.Safari");
        CHECK(command_line(Verb::Hide, "com.apple.Safari") == "HIDE com.apple.Safari");
        CHECK(command_line(Verb::Quit, "com.apple.Dock").empty());
        CHECK(command_line(Verb::Quit, "com.apple.finder").empty());
        CHECK(command_line(Verb::Hide, "com.apple.finder") == "HIDE com.apple.finder");
        CHECK(command_line(Verb::Activate, "a b").empty());
        CHECK(command_line(Verb::Activate, "x'$(reboot)").empty());
        CHECK(command_line(Verb::Activate, "").empty());
        // Every line is something send_guest_command accepts: [A-Za-z0-9+/=_.\- ] only.
        for (char c : command_line(Verb::Activate, "org.foo-bar_baz.App2"))
            CHECK(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' || c == ' ');
    }
    // Model: merge with Windows windows, freshness, JSON.
    Model m;
    {
        std::string err;
        CHECK(!m.known(t));
        CHECK(m.on_line('A', b64(kGuestJson), t, err));
        CHECK(m.known(t) && !m.known(t + kStaleMs + 1));
        m.set_host_windows({{"com.apple.Safari", 10}, {"com.apple.Safari", 11}, {"com.apple.mail", 12}, {"", 13}});
        CHECK(m.find("com.apple.Safari")->windows_on_host == 2);
        CHECK(m.find("com.apple.mail")->windows_on_host == 1);
        CHECK(m.find("com.menu.only")->windows_on_host == 0);
        // A new snapshot keeps the merge.
        std::vector<MacApp> v; parse_apps(b64(kGuestJson), v, err);
        CHECK(!m.set_apps(v, t + 1));                     // unchanged
        CHECK(m.find("com.apple.Safari")->windows_on_host == 2);
        v.pop_back();
        CHECK(m.set_apps(v, t + 2));                      // changed
        CHECK(!m.find("com.z.bg"));
        CHECK(m.on_line('A', b64(kGuestJson), t + 3, err));
        auto sorted = m.sorted();
        CHECK(sorted.size() == 4 && sorted[0].bundle == "com.apple.mail" && sorted[1].bundle == "com.apple.Safari" &&
              sorted[2].policy == Policy::Accessory && sorted[3].policy == Policy::Prohibited);
        mj::Value j;
        CHECK(mj::parse(m.apps_json(t + 3), j) && j.boolean("known", false));
        CHECK(j.get("apps")->a.size() == 4 && j.get("apps")->a[1].num("windows_on_host", -1) == 2);
        CHECK(!m.on_line('X', "", t, err));
        MenuBar mb; mb.bundle = "com.apple.Safari"; mb.ax = true; MenuItem it; it.title = "File \"x\""; mb.items.push_back(it);
        m.set_menu(mb);
        CHECK(mj::parse(m.menu_json(), j) && j.str("bundle") == "com.apple.Safari" && j.get("items")->a[0].str("title") == "File \"x\"");
    }
    // Tray section.
    {
        auto s = tray_section(m, t + 3);
        CHECK(s.items.size() >= 5);
        CHECK(s.items[0].header && s.items[0].label == "Running on the Mac");
        CHECK(s.items[1].label == "mail (hidden)" && s.items[2].label == "Safari  (3)");
        CHECK(s.items[3].header && s.items[3].label == "In the Mac menu bar");
        CHECK(s.items.back().label == "Background (1)" && s.items.back().submenu.size() == 1);
        // Click and right-click ids decode to commands; Quit is absent for protected apps.
        auto c = decode_tray_id(s, s.items[2].id);
        CHECK(c && c->bundle == "com.apple.Safari" && c->verb == Verb::Activate);
        bool has_quit = false;
        for (auto& [id, label] : s.items[2].context)
            if (label == "Quit") { auto q = decode_tray_id(s, id); has_quit = q && q->verb == Verb::Quit && q->bundle == "com.apple.Safari"; }
        CHECK(has_quit);
        CHECK(!decode_tray_id(s, kTrayBase + 400));
        CHECK(!decode_tray_id(s, 5));
        Model fin;
        std::vector<MacApp> v(1); v[0].bundle = "com.apple.finder"; v[0].name = "Finder"; v[0].pid = 3;
        fin.set_apps(v, t);
        auto fs = tray_section(fin, t);
        for (auto& [id, label] : fs.items[1].context) CHECK(label != "Quit");
        CHECK(tray_section(Model{}, t).items[0].label == "Running on the Mac: not connected");
    }
    // Taskbar entries: windowless apps are what the "WSM Mac" button is for.
    {
        auto e = taskbar_entries(m, t + 3);
        CHECK(e.size() == 3);
        CHECK(e[0].bundle == "com.apple.mail" && e[0].category == "Open in windows");
        CHECK(e[2].bundle == "com.menu.only" && e[2].category == "In the Mac menu bar" && e[2].arguments == "--mac-app activate com.menu.only");
        CHECK(taskbar_entries(Model{}, t).empty());
    }
    // Endpoints.
    {
        std::vector<std::string> sent;
        auto send = [&](const std::string& l) { sent.push_back(l); return true; };
        auto r = handle_api("GET", "/api/mac/apps", "", m, t + 3, send);
        CHECK(r && r->status == 200 && r->json.find("\"com.apple.Safari\"") != std::string::npos);
        r = handle_api("GET", "/api/mac/menubar", "", m, t + 3, send);
        CHECK(r && r->status == 200);
        r = handle_api("POST", "/api/mac/apps/activate", "{\"bundle\":\"com.apple.Safari\"}", m, t, send);
        CHECK(r && r->status == 200 && sent.back() == "ACTIVATE com.apple.Safari");
        r = handle_api("POST", "/api/mac/apps/quit", "{\"bundle\":\"com.apple.dock\"}", m, t, send);
        CHECK(r && r->status == 400 && r->json.find("protected") != std::string::npos);
        r = handle_api("POST", "/api/mac/apps/hide", "{\"bundle\":\"com.not.running\"}", m, t, send);
        CHECK(r && r->status == 404);
        r = handle_api("POST", "/api/mac/apps/hide", "{\"bundle\":\"a;b\"}", m, t, send);
        CHECK(r && r->status == 400);
        r = handle_api("GET", "/api/mac/apps/quit", "", m, t, send);
        CHECK(r && r->status == 405);
        r = handle_api("POST", "/api/mac/apps/sync", "", m, t, send);
        CHECK(r && r->status == 200 && sent.back() == "APPS_SYNC");
        auto offline = [](const std::string&) { return false; };
        r = handle_api("POST", "/api/mac/apps/activate", "{\"bundle\":\"com.apple.Safari\"}", m, t, offline);
        CHECK(r && r->status == 503);
        CHECK(!handle_api("GET", "/api/other", "", m, t, send));
    }
    // Stub for the Manager page.
    {
        auto s = stub_model(t);
        CHECK(s.apps().size() == 4 && s.find("com.apple.Safari")->windows_on_host == 2 && s.menu().ax);
    }
    // Dock badges as taskbar overlays.
    {
        CHECK(badge_overlay_text("") == "" && badge_overlay_text("  ") == "" && badge_overlay_text("0") == "");
        CHECK(badge_overlay_text("3") == "3" && badge_overlay_text(" 12 ") == "12" && badge_overlay_text("99") == "99");
        CHECK(badge_overlay_text("100") == "99+" && badge_overlay_text("123456789") == "99+" && badge_overlay_text("1234567890") == "1");
        CHECK(badge_overlay_text("!") == "!" && badge_overlay_text("New") == "N" && badge_overlay_text("\xE2\x80\xA2") == "\xE2\x80\xA2");
        CHECK(badge_description("Mail", "3") == "Mail: 3 new" && badge_description("Slack", "!") == "Slack: badge" && badge_description("X", "").empty());
        Model m;
        std::vector<MacApp> v(2);
        v[0].bundle = "com.apple.mail"; v[0].name = "Mail"; v[0].badge = "3";
        v[1].bundle = "com.apple.Safari"; v[1].name = "Safari";
        m.set_apps(v, t);
        BadgeTracker bt;
        std::vector<HostWindow> w = {{"com.apple.mail", 1}, {"com.apple.mail", 2}, {"com.apple.Safari", 3}};
        auto c = bt.changes(m, w, t);
        CHECK(c.size() == 2 && c[0].wid == 1 && c[0].text == "3" && c[0].description == "Mail: 3 new" && c[1].wid == 2);
        CHECK(bt.changes(m, w, t).empty());                                  // nothing changed
        w.push_back({"com.apple.mail", 4});
        c = bt.changes(m, w, t);
        CHECK(c.size() == 1 && c[0].wid == 4 && c[0].text == "3");           // a new window gets the badge
        v[0].badge = "120"; m.set_apps(v, t);
        c = bt.changes(m, w, t);
        CHECK(c.size() == 3 && c[0].text == "99+");
        v[0].badge = ""; m.set_apps(v, t);
        c = bt.changes(m, w, t);
        CHECK(c.size() == 3 && c[0].text.empty() && c[2].wid == 4);          // cleared everywhere
        v[0].badge = "1"; m.set_apps(v, t);
        bt.changes(m, w, t);
        w.erase(w.begin());                                                  // window 1 closed
        CHECK(bt.changes(m, w, t).empty());
        c = bt.changes(m, w, t + kStaleMs);                                  // the list went stale
        CHECK(c.size() == 2 && c[0].text.empty() && c[1].text.empty());
        m.clear();
        CHECK(bt.changes(m, w, t).empty());                                  // already cleared
    }
    // The taskbar button and its jump list.
    {
        TaskbarEntry win{"a.b", "A", "", "Open in windows", "--mac-app activate a.b"};
        TaskbarEntry bg{"c.d", "C", "", "Running on the Mac", "--mac-app activate c.d"};
        TaskbarEntry menu{"e.f", "E", "", "In the Mac menu bar", "--mac-app activate e.f"};
        CHECK(!taskbar_button_wanted({}) && !taskbar_button_wanted({win}));
        CHECK(taskbar_button_wanted({win, bg}) && taskbar_button_wanted({menu}));
        auto kept = without_removed({win, bg, menu}, {"--mac-app activate c.d", "something else"});
        CHECK(kept.size() == 2 && kept[0].bundle == "a.b" && kept[1].bundle == "e.f");
        JumpListThrottle th;
        CHECK(th.due({}, 0));                     // the first commit (an empty list clears an old one)
        th.committed({}, 0);
        CHECK(!th.due({}, 10000));                // unchanged
        CHECK(!th.due({bg}, 4999));               // changed, too soon
        CHECK(th.due({bg}, 5000));
        th.committed({bg}, 5000);
        CHECK(!th.due({bg}, 20000));
        bg.title = "C (2)";
        CHECK(th.due({bg}, 20000));               // a badge change is a change
        th.committed({bg}, 20000);
        th.reset();                               // the list was deleted: the same entries are due again
        CHECK(!th.due({bg}, 24999) && th.due({bg}, 25000));
    }
    // `wsm mac-app` against the real endpoints (a fake wsmd).
    {
        auto m = stub_model(t);
        std::vector<std::string> sent;
        bool online = true, running = true;
        std::string last_path;
        DaemonCall call = [&](const std::string& method, const std::string& path, const std::string& body, std::string& out) {
            if (!running) return 0;
            last_path = path;
            auto r = handle_api(method, path, body, m, t, [&](const std::string& l) { if (online) sent.push_back(l); return online; });
            if (!r) { out = "{\"ok\":false,\"error\":\"not found\"}"; return 404; }
            out = r->json;
            return r->status;
        };
        std::ostringstream o, e;
        CHECK(cli_command({}, call, o, e) == 0);
        CHECK(o.str().find("Safari  com.apple.Safari [front]") != std::string::npos);
        CHECK(o.str().find("Mail  com.apple.mail (3)") != std::string::npos);
        CHECK(o.str().find("Menu Bar Clock  com.example.menubar [menu bar]") != std::string::npos);
        CHECK(o.str().find("Sync Helper  com.example.sync [background]") != std::string::npos);
        o.str("");
        CHECK(cli_command({"list", "--json"}, call, o, e) == 0 && o.str().rfind("{\"known\":true", 0) == 0);
        CHECK(cli_command({"activate", "com.apple.mail"}, call, o, e) == 0 && sent.back() == "ACTIVATE com.apple.mail");
        CHECK(cli_command({"hide", "com.apple.Safari"}, call, o, e) == 0 && sent.back() == "HIDE com.apple.Safari");
        CHECK(cli_command({"sync"}, call, o, e) == 0 && sent.back() == "APPS_SYNC");
        const size_t n = sent.size();
        e.str("");
        CHECK(cli_command({"quit", "com.apple.finder"}, call, o, e) == 1 && e.str().find("protected") != std::string::npos);
        e.str("");
        CHECK(cli_command({"quit", "com.example.gone"}, call, o, e) == 1 && e.str().find("not running") != std::string::npos);
        last_path.clear();
        CHECK(cli_command({"quit", "a;rm -rf /"}, call, o, e) == 2 && last_path.empty());   // refused before wsmd
        CHECK(cli_command({"frobnicate"}, call, o, e) == 2);
        CHECK(cli_command({"activate"}, call, o, e) == 2);
        CHECK(cli_command({"list", "extra"}, call, o, e) == 2);
        CHECK(sent.size() == n);
        online = false; e.str("");
        CHECK(cli_command({"activate", "com.apple.mail"}, call, o, e) == 1 && e.str().find("mac not connected") != std::string::npos);
        running = false; e.str("");
        CHECK(cli_command({"list"}, call, o, e) == 1 && e.str().find("WSM is not running") != std::string::npos);
        running = true;
        Model empty;
        m = empty; o.str("");
        CHECK(cli_command({"list"}, call, o, e) == 0 && o.str().find("not connected") != std::string::npos);
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_mac_apps_tests: ok\n";
    return 0;
}
