// Mac download progress on the taskbar, host model (src/wsm-runtime/include/wsm/progress_model.hpp) and its
// wiring in guestint::Integration: the P line, which buttons get which bar, staleness, and disconnects.
// Pure: runs anywhere.
#include "wsm/guest_integration.hpp"
#include "wsm/progress_model.hpp"
#include <iostream>
using namespace wsm::runtime;
using namespace wsm::runtime::macprogress;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string P(const std::string& json) { return nt::b64_encode_str(json); }

int main() {
    // Parsing.
    {
        auto r = parse(P("{\"v\":1,\"active\":2,\"permille\":431,\"bundle\":\"com.apple.Safari\"}"));
        CHECK(r && r->active == 2 && r->permille == 431 && r->bundle == "com.apple.Safari");
        r = parse(P("{\"v\":1,\"active\":1,\"permille\":-1}"));
        CHECK(r && r->active == 1 && r->permille == -1 && r->bundle.empty());
        r = parse(P("{\"v\":1,\"active\":1,\"permille\":-55}"));
        CHECK(r && r->permille == -1);
        r = parse(P("{\"v\":1,\"active\":1,\"permille\":4000,\"bundle\":\"bad bundle;rm\"}"));
        CHECK(r && r->permille == 1000 && r->bundle.empty());
        r = parse(P("{\"v\":1,\"active\":0,\"permille\":700,\"bundle\":\"com.apple.Safari\"}"));
        CHECK(r && r->active == 0 && r->permille == 0 && r->bundle.empty());
        CHECK(!parse(P("{\"v\":2,\"active\":1}")));
        CHECK(!parse(P("{\"v\":1}")));
        CHECK(!parse(P("{\"v\":1,\"active\":-1}")));
        CHECK(!parse(P("{\"v\":1,\"active\":1e12}")));
        CHECK(!parse(P("[1]")));
        CHECK(!parse("!!!"));
        CHECK(!parse(P("{\"v\":1,\"active\":1,\"bundle\":\"" + std::string(2000, 'a') + "\"}")));
        CHECK(bar_for({0, 500, ""}) == Bar{});
        CHECK((bar_for({1, -1, ""}) == Bar{State::Indeterminate, 0}));
        CHECK((bar_for({3, 250, ""}) == Bar{State::Normal, 250}));
    }
    // Tracker: the app's windows get the bar; others don't; diffs only.
    {
        Tracker t;
        std::vector<macapps::HostWindow> w = {{"com.apple.Safari", 1}, {"com.apple.mail", 2}, {"com.apple.Safari", 3}};
        CHECK(t.changes(w, 0).empty());
        t.on_report({1, 100, "com.apple.Safari"}, 1000);
        auto c = t.changes(w, 1000);
        CHECK(c.size() == 2 && c[0].wid == 1 && c[1].wid == 3 && (c[0].bar == Bar{State::Normal, 100}));
        CHECK(t.active(1000));
        CHECK(t.changes(w, 1500).empty());
        t.on_report({1, 150, "com.apple.Safari"}, 2000);
        c = t.changes(w, 2000);
        CHECK(c.size() == 2 && c[1].bar.permille == 150);
        // A new Safari window joins; one goes away (no change for the one that is gone).
        w = {{"com.apple.Safari", 1}, {"com.apple.mail", 2}, {"com.apple.Safari", 4}};
        c = t.changes(w, 2100);
        CHECK(c.size() == 1 && c[0].wid == 4 && c[0].bar.permille == 150);
        // Size unknown -> indeterminate.
        t.on_report({2, -1, "com.apple.Safari"}, 3000);
        c = t.changes(w, 3000);
        CHECK(c.size() == 2 && c[0].bar.state == State::Indeterminate);
        // Another app: bars move.
        t.on_report({1, 500, "com.apple.mail"}, 4000);
        c = t.changes(w, 4000);
        CHECK(c.size() == 3);
        for (auto& x : c) CHECK(x.wid == 2 ? (x.bar == Bar{State::Normal, 500}) : x.bar.state == State::None);
        // Idle clears.
        t.on_report({0, 0, ""}, 5000);
        c = t.changes(w, 5000);
        CHECK(c.size() == 1 && c[0].wid == 2 && c[0].bar.state == State::None);
        CHECK(!t.active(5000));
        CHECK(t.changes(w, 5100).empty());
        // No bundle: no window gets a bar.
        t.on_report({1, 300, ""}, 6000);
        CHECK(t.changes(w, 6000).empty());
        // Stale after 30 s without a report; a refresh keeps it.
        t.on_report({1, 300, "com.apple.Safari"}, 7000);
        CHECK(t.changes(w, 7000).size() == 2);
        CHECK(t.changes(w, 7000 + kStaleMs).empty());
        c = t.changes(w, 7000 + kStaleMs + 1);
        CHECK(c.size() == 2 && c[0].bar.state == State::None);
        t.on_report({1, 300, "com.apple.Safari"}, 50000);
        CHECK(t.changes(w, 50000).size() == 2);
        t.on_report({1, 300, "com.apple.Safari"}, 59000);
        CHECK(t.changes(w, 59000).empty());
        CHECK(t.changes(w, 85000).empty());
        // clear() (guest went away).
        t.clear();
        c = t.changes(w, 85001);
        CHECK(c.size() == 2 && c[1].bar.state == State::None);
    }
    // Through Integration.
    {
        guestint::Integration in;
        in.on_connection(true, 0);
        in.set_host_windows({{"com.apple.Safari", 7}});
        in.on_guest_event('P', P("{\"v\":1,\"active\":1,\"permille\":42,\"bundle\":\"com.apple.Safari\"}"), 100);
        auto c = in.progress_changes(100);
        CHECK(c.size() == 1 && c[0].wid == 7 && (c[0].bar == Bar{State::Normal, 42}));
        in.on_guest_event('P', "not base64!", 200);
        CHECK(in.progress_changes(200).empty());
        CHECK(in.stats_json().find("\"bad_lines\":1") != std::string::npos);
        in.on_connection(false, 300);
        c = in.progress_changes(300);
        CHECK(c.size() == 1 && c[0].bar.state == State::None);
    }
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_progress_tests: ok\n";
    return 0;
}
