// wsmd glue (src/wsm-runtime/include/wsm/guest_integration.hpp): connection changes, A/M/L events,
// the outgoing queue, /api/mac/* and /api/companion/* routing. Pure: runs anywhere.
#include "wsm/guest_integration.hpp"

#include <iostream>
#include <thread>

using namespace wsm::runtime;
using namespace wsm::runtime::guestint;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string A(const std::string& json) { return nt::b64_encode_str(json); }
static const std::string kApps =
    "{\"v\":1,\"apps\":[{\"bundle\":\"com.apple.Safari\",\"name\":\"Safari\",\"pid\":501,\"policy\":\"regular\",\"hidden\":false,"
    "\"active\":true,\"windows\":1,\"badge\":\"\",\"icon\":\"\",\"path\":\"/Applications/Safari.app\"},"
    "{\"bundle\":\"com.apple.finder\",\"name\":\"Finder\",\"pid\":300,\"policy\":\"regular\",\"hidden\":false,"
    "\"active\":false,\"windows\":0,\"badge\":\"\",\"icon\":\"\",\"path\":\"/System/Library/CoreServices/Finder.app\"}]}";
static std::string L(const std::string& kind, const std::string& target) {
    return nt::b64_encode_str("{\"v\":1,\"kind\":" + mj::quote(kind) + ",\"target\":" + mj::quote(target) + "}");
}
static std::vector<std::string> lines(Integration& g) {
    std::vector<std::string> v;
    for (auto& o : g.take(0)) v.push_back(o.line);
    return v;
}

int main() {
    mj::Value v;
    // Disconnected: nothing is queued, commands fail, the tray says so.
    {
        Integration g;
        CHECK(!g.connected() && lines(g).empty());
        CHECK(!g.mac_command(macapps::Verb::Activate, "com.apple.Safari"));
        CHECK(!g.set_snapshot(companion::stub_snapshot()));
        auto t = g.tray_section(1000);
        CHECK(t.items.size() == 1 && t.items[0].label.find("not connected") != std::string::npos);
        auto r = g.handle_api("POST", "/api/mac/apps/activate", "{\"bundle\":\"com.apple.Safari\"}", 1000);
        CHECK(r && r->status == 503);
        CHECK(!g.handle_api("GET", "/api/vm/status", "", 1000));
    }
    // Connect: APPS_SYNC, and the snapshot held while disconnected goes out.
    {
        Integration g;
        g.set_share("/Users/wsm/Windows", {"C"}, true);
        CHECK(!g.set_snapshot(companion::stub_snapshot()));
        g.on_connection(true, 1000);
        g.on_connection(true, 1001);                       // no change: nothing new
        auto q = lines(g);
        CHECK(q.size() == 1 && q[0] == "APPS_SYNC");
        CHECK(g.set_snapshot(companion::stub_snapshot()));
        q = lines(g);
        CHECK(q.size() == 1 && q[0].rfind("W ", 0) == 0);
        CHECK(!g.set_snapshot(companion::stub_snapshot())); // unchanged
        // Only the newest W waits in the queue.
        auto s = companion::stub_snapshot();
        s.apps[1].running = true;
        CHECK(g.set_snapshot(s));
        s.apps[0].running = false;
        CHECK(g.set_snapshot(s));
        q = lines(g);
        CHECK(q.size() == 1 && q[0] == companion::w_line(s));

        // A/M lines feed the model; the tray and the API see them.
        CHECK(!g.on_guest_event('A', A(kApps), 2000));
        CHECK(!g.on_guest_event('A', "!!!", 2001));        // bad line: counted, ignored
        auto t = g.tray_section(2002);
        CHECK(t.bundles.size() == 2);
        auto r = g.handle_api("GET", "/api/mac/apps", "", 2003);
        CHECK(r && r->status == 200 && mj::parse(r->json, v) && v.get("apps")->a.size() == 2 && v.boolean("known", false));
        r = g.handle_api("POST", "/api/mac/apps/quit", "{\"bundle\":\"com.apple.finder\"}", 2004);
        CHECK(r && r->status == 400);                      // protected
        r = g.handle_api("POST", "/api/mac/apps/hide", "{\"bundle\":\"com.apple.Safari\"}", 2005);
        CHECK(r && r->status == 200);
        CHECK(g.mac_command(macapps::Verb::Activate, "com.apple.Safari"));
        CHECK(g.mac_command(macapps::Verb::Activate, "com.apple.Safari"));   // the same command queued once
        CHECK(!g.mac_command(macapps::Verb::Quit, "com.apple.finder"));
        CHECK(!g.mac_command(macapps::Verb::Activate, "bad bundle;rm"));
        q = lines(g);
        CHECK(q.size() == 2 && q[0] == "HIDE com.apple.Safari" && q[1] == "ACTIVATE com.apple.Safari");
        CHECK(g.handle_api("GET", "/api/mac/nothing", "", 2006)->status == 404);
        g.set_host_windows({{"com.apple.Safari", 7}});
        r = g.handle_api("GET", "/api/mac/apps", "", 2007);
        CHECK(mj::parse(r->json, v) && v.get("apps")->a[0].num("windows_on_host", 0) + v.get("apps")->a[1].num("windows_on_host", 0) == 1);
        CHECK(g.badge_changes(2008).empty());              // Safari has no badge
        std::string badged = kApps;
        badged.replace(badged.find("\"badge\":\"\""), 10, "\"badge\":\"4\"");
        CHECK(!g.on_guest_event('A', A(badged), 2009));
        auto bc = g.badge_changes(2010);
        CHECK(bc.size() == 1 && bc[0].wid == 7 && bc[0].text == "4" && bc[0].description == "Safari: 4 new");
        CHECK(g.badge_changes(2011).empty());

        // L: allowed requests come back to the caller; refused ones are counted.
        auto d = g.on_guest_event('L', L("app", companion::stub_snapshot().apps[0].id), 3000);
        CHECK(d && d->allowed && d->kind == companion::Kind::App);
        CHECK(!g.on_guest_event('L', L("app", "C:\\Windows\\System32\\cmd.exe"), 3001));
        CHECK(!g.on_guest_event('L', L("file", "/Users/wsm/Windows/C/x/setup.exe"), 3002));
        d = g.on_guest_event('L', L("file", "/Users/wsm/Windows/C/x/a.txt"), 3003);
        CHECK(d && d->resolved == "C:\\x\\a.txt");
        CHECK(!g.on_guest_event('L', L("file", "/Users/wsm/Windows/D/x/a.txt"), 3004));   // D not shared
        CHECK(mj::parse(g.stats_json(), v) && v.num("refused_launches", 0) == 3 && v.num("bad_lines", 0) == 1);

        // Companion endpoints.
        r = g.handle_api("GET", "/api/companion/snapshot", "", 3100);
        CHECK(r && r->status == 200 && mj::parse(r->json, v) && v.num("v", 0) == 1);
        r = g.handle_api("POST", "/api/companion/push", "", 3101);
        CHECK(r && r->status == 200 && lines(g).size() == 1);
        r = g.handle_api("GET", "/api/companion/log", "", 3102);
        CHECK(r && r->status == 200 && r->json.find("a.txt") == std::string::npos && r->json.find("\"now_ms\":3102") != std::string::npos);

        // Disconnect: the Mac apps are forgotten and the queue is emptied.
        g.mac_command(macapps::Verb::Activate, "com.apple.Safari");
        g.on_connection(false, 4000);
        CHECK(lines(g).empty());
        bc = g.badge_changes(4000);                        // disconnected: the badge goes
        CHECK(bc.size() == 1 && bc[0].wid == 7 && bc[0].text.empty());
        CHECK(g.tray_section(4001).bundles.empty());
        r = g.handle_api("GET", "/api/mac/apps", "", 4002);
        CHECK(mj::parse(r->json, v) && !v.boolean("known", true) && v.get("apps")->a.empty());
        // Reconnect: W goes out again even though the snapshot did not change.
        g.on_connection(true, 5000);
        CHECK(g.set_snapshot(s));
        q = lines(g);
        CHECK(q.size() == 2 && q[0] == "APPS_SYNC" && q[1].rfind("W ", 0) == 0);
    }
    // Shared drives off: every file/folder request is refused.
    {
        Integration g;
        g.set_share("/Users/wsm/Windows", {"C"}, false);
        g.on_connection(true, 0);
        g.set_snapshot(companion::stub_snapshot());
        CHECK(!g.on_guest_event('L', L("folder", "/Users/wsm/Windows/C/x"), 10));
        CHECK(g.on_guest_event('L', L("url", "https://example.com/"), 11));
    }
    // Companion off.
    {
        Integration g(false);
        g.on_connection(true, 0);
        lines(g);
        CHECK(!g.set_snapshot(companion::stub_snapshot()) && lines(g).empty());
        CHECK(!g.on_guest_event('L', L("url", "https://example.com/"), 1));
        CHECK(g.handle_api("GET", "/api/companion/snapshot", "", 2)->status == 503);
    }
    // The queue is bounded.
    {
        Integration g;
        g.on_connection(true, 0);
        lines(g);
        for (int i = 0; i < 100; ++i) g.mac_command(macapps::Verb::Activate, "com.example.app" + std::to_string(i));
        auto q = lines(g);
        CHECK(q.size() == Integration::kMaxQueue && q.back() == "ACTIVATE com.example.app99");
        CHECK(mj::parse(g.stats_json(), v) && v.num("dropped", 0) == 100 - static_cast<double>(Integration::kMaxQueue));
    }
    // take() wakes the sender when a line is queued, and stop() releases it.
    {
        Integration g;
        g.on_connection(true, 0);
        lines(g);
        std::vector<Outgoing> got;
        std::thread sender([&] { got = g.take(5000); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        g.mac_command(macapps::Verb::Hide, "com.apple.Safari");
        sender.join();
        CHECK(got.size() == 1 && got[0].line == "HIDE com.apple.Safari" && got[0].max_len == 4096);
        std::thread waiter([&] { got = g.take(5000); });
        g.stop();
        waiter.join();
        CHECK(got.empty() && g.stopping());
    }
    // The Mac's watchdog (G lines, docs/guest-watchdog.md): parsed, validated, kept across a disconnect.
    {
        using namespace wsm::runtime::macwatch;
        auto G = [](const std::string& j) { return nt::b64_encode_str(j); };
        auto r = parse(G("{\"v\":1,\"level\":\"alert\",\"summary\":\"crash loop: com.apple.bluetoothd restarted 20 times in 10 min\","
                         "\"updated\":1797300000,\"load1\":3.5,\"ncpu\":8}"));
        CHECK(r && r->level == "alert" && r->ncpu == 8 && r->load1 == 3.5 && r->updated == 1797300000);
        CHECK(!parse(G("{\"v\":2,\"level\":\"ok\",\"summary\":\"x\"}")));          // another version
        CHECK(!parse(G("{\"v\":1,\"level\":\"panic\",\"summary\":\"x\"}")));       // not a level
        CHECK(!parse(G("[1,2]")) && !parse("not base64!") && !parse(""));
        CHECK(!parse(G("{\"v\":1,\"level\":\"ok\",\"summary\":\"" + std::string(5000, 'x') + "\"}")));   // too long
        // control characters and a broken UTF-8 byte do not reach the status; the length is bounded
        auto c = parse(G("{\"v\":1,\"level\":\"warn\",\"summary\":\"slow\\nnow \xff\xc3\xa9" + std::string(600, 'y') + "\"}"));
        CHECK(c && c->summary.rfind("slow now \xc3\xa9y", 0) == 0 && c->summary.size() <= kMaxSummary);
        CHECK(c && c->summary.find('\n') == std::string::npos);
        // through the Integration: null before the first report, then level + summary + age
        Integration g;
        CHECK(g.watchdog_json(1000) == "null");
        g.on_connection(true, 1000);
        CHECK(!g.on_guest_event('G', G("{\"v\":1,\"level\":\"ok\",\"summary\":\"ok: load 1.2 on 8 CPUs\"}"), 2000));
        CHECK(mj::parse(g.watchdog_json(5000), v) && v.str("level") == "ok" && v.str("summary") == "ok: load 1.2 on 8 CPUs" &&
              v.num("age_ms", -1) == 3000 && !v.boolean("stale", true));
        g.on_guest_event('G', "garbage", 6000);   // a bad line keeps the last good one
        CHECK(mj::parse(g.watchdog_json(6000), v) && v.str("level") == "ok");
        g.on_guest_event('G', G("{\"v\":1,\"level\":\"alert\",\"summary\":\"kernel panic just now\"}"), 7000);
        g.on_connection(false, 8000);              // the Mac went away: what it said last is kept, and ages
        CHECK(mj::parse(g.watchdog_json(7000 + kStaleMs + 1), v) && v.str("level") == "alert" && v.boolean("stale", false));
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_guest_integration_tests: ok\n";
    return 0;
}
