// Tests for the macOS visual effects setting (src/wsm-runtime/include/wsm/macos_glass.hpp): settings (de)serialization
// and the macos.json shared with SIP, the POST body, the guest's answers to `wsmg glass status --json | on | off`, the
// connect-time apply, the API's JSON (SIP and transparency in one object) and `wsm glass` against a fake guest and wsmd.
#include <sstream>

#include "test_util.hpp"
#include "wsm/macos_glass.hpp"

using namespace wsm::runtime;

static std::string status_line(const std::string& setting, const std::string& macos, int sims = 3, int reduced = 0) {
    return "{\"setting\":\"" + setting + "\",\"macos\":\"" + macos + "\",\"simulators\":" + std::to_string(sims) +
           ",\"simulators_reduced\":" + std::to_string(reduced) + "}";
}

static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

static void test_settings_json() {
    glass::Settings s;
    CHECK_EQ(s.transparency, std::string("full"));
    CHECK_EQ(glass::settings_json(s), std::string("{\"transparency\":\"full\"}"));
    glass::Settings t;
    CHECK_EQ(glass::merge_settings(t, "{\"transparency\":\"reduced\"}"), std::string());
    CHECK_EQ(t.transparency, std::string("reduced"));
    // SIP's keys are skipped
    glass::Settings u;
    CHECK_EQ(glass::merge_settings(u, "{\"sip\":\"on\",\"sip_acknowledged\":true,\"transparency\":\"reduced\"}"), std::string());
    CHECK_EQ(u.transparency, std::string("reduced"));
    CHECK_EQ(glass::merge_settings(u, "{\"sip\":\"off\"}"), std::string());
    CHECK_EQ(u.transparency, std::string("reduced"));
    // bad files leave it alone
    CHECK(!glass::merge_settings(u, "{\"transparency\":\"on\"}").empty());
    CHECK(!glass::merge_settings(u, "{\"transparency\":false}").empty());
    CHECK(!glass::merge_settings(u, "{\"transparency\":\"full\",\"other\":1}").empty());
    CHECK(!glass::merge_settings(u, "nope").empty());
    CHECK_EQ(u.transparency, std::string("reduced"));
}

// runtime\config\macos.json: saving one setting keeps the other.
static void test_shared_file() {
    // no file yet
    CHECK_EQ(glass::macos_file_json("", "{\"transparency\":\"reduced\"}"),
             std::string("{\"sip\":\"off\",\"sip_acknowledged\":false,\"transparency\":\"reduced\"}"));
    // a SIP save keeps transparency
    const std::string f1 = "{\"sip\":\"off\",\"sip_acknowledged\":false,\"transparency\":\"reduced\"}\n";
    sip::Settings s;
    s.sip = "on";
    s.acknowledged = true;
    const std::string f2 = glass::macos_file_json(f1, sip::settings_json(s));
    CHECK_EQ(f2, std::string("{\"sip\":\"on\",\"sip_acknowledged\":true,\"transparency\":\"reduced\"}"));
    // a transparency save keeps SIP
    const std::string f3 = glass::macos_file_json(f2, glass::settings_json(glass::Settings{}));
    CHECK_EQ(f3, std::string("{\"sip\":\"on\",\"sip_acknowledged\":true,\"transparency\":\"full\"}"));
    // the file from before this setting (SIP only) and both readers on the result
    const std::string f4 = glass::macos_file_json("{\"sip\":\"on\",\"sip_acknowledged\":true}", "{\"transparency\":\"reduced\"}");
    sip::Settings rs;
    glass::Settings rg;
    CHECK_EQ(sip::merge_settings(rs, f4), std::string());
    CHECK_EQ(glass::merge_settings(rg, f4), std::string());
    CHECK_EQ(rs.sip, std::string("on"));
    CHECK(rs.acknowledged);
    CHECK_EQ(rg.transparency, std::string("reduced"));
}

static void test_parse_request() {
    std::string m;
    CHECK_EQ(glass::parse_request("{\"transparency\":\"full\"}", m), std::string());
    CHECK_EQ(m, std::string("full"));
    CHECK_EQ(glass::parse_request(" { \"transparency\" : \"reduced\" } ", m), std::string());
    CHECK_EQ(m, std::string("reduced"));
    m = "unchanged";
    CHECK(!glass::parse_request("", m).empty());
    CHECK(!glass::parse_request("{}", m).empty());
    CHECK(!glass::parse_request("{\"transparency\":\"on\"}", m).empty());
    CHECK(!glass::parse_request("{\"transparency\":true}", m).empty());
    CHECK(!glass::parse_request("{\"transparency\":\"full\",\"sip\":\"off\"}", m).empty());
    CHECK(!glass::parse_request("{\"sip\":\"off\"}", m).empty());
    CHECK_EQ(m, std::string("unchanged"));
    CHECK_EQ(glass::post_target("{\"transparency\":\"full\"}"), std::string("transparency"));
    CHECK_EQ(glass::post_target("{\"sip\":\"x\"}"), std::string("sip"));
    CHECK_EQ(glass::post_target("{\"sip\":\"on\",\"transparency\":\"full\"}"), std::string());
    CHECK_EQ(glass::post_target("{\"other\":1}"), std::string());
    CHECK_EQ(glass::post_target("junk"), std::string());
}

static void test_commands() {
    CHECK_EQ(glass::status_command(), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" glass status --json"));
    CHECK_EQ(glass::set_command("full"), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" glass on"));
    CHECK_EQ(glass::set_command("reduced"), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" glass off"));
    CHECK_EQ(glass::set_command("on"), std::string());
    CHECK_EQ(glass::set_command("full; reboot"), std::string());
}

static void test_parse_status() {
    auto r = glass::parse_status(0, "Warning: Permanently added host\nSetting: full\n" + status_line("full", "reduced", 4, 1) + "\n");
    CHECK(r.problem == glass::Problem::None);
    CHECK(r.have_status);
    CHECK_EQ(r.status.setting, std::string("full"));
    CHECK_EQ(r.status.macos, std::string("reduced"));
    CHECK_EQ(r.status.simulators, 4);
    CHECK_EQ(r.status.simulators_reduced, 1);
    CHECK_EQ(glass::guest_json(r.status), status_line("full", "reduced", 4, 1));
    CHECK(glass::parse_status(0, status_line("reduced", "unknown", 0, 0) + "\r\n").problem == glass::Problem::None);
    // missing counts read as 0
    r = glass::parse_status(0, "{\"setting\":\"full\",\"macos\":\"full\"}");
    CHECK(r.problem == glass::Problem::None);
    CHECK_EQ(r.status.simulators, 0);
    // payload missing, broken, ssh gone
    CHECK(glass::parse_status(199, "").problem == glass::Problem::NoWsmg);
    CHECK(glass::parse_status(127, "wsmg: missing file\n").problem == glass::Problem::NoWsmg);
    CHECK(glass::parse_status(255, "").problem == glass::Problem::Unreachable);
    CHECK(glass::parse_status(-1, "").problem == glass::Problem::Unreachable);
    // an older payload: wsmg's "unknown command: glass"
    r = glass::parse_status(2, "usage: wsmg <command> [args]\nwsmg: unknown command: glass\n");
    CHECK(r.problem == glass::Problem::OldPayload);
    CHECK_EQ(r.detail, std::string("wsmg: unknown command: glass"));
    CHECK_EQ(std::string(glass::problem_name(r.problem)), std::string("old_payload"));
    // JSON that is not the contract
    CHECK(glass::parse_status(0, "{\"setting\":\"on\",\"macos\":\"full\"}").problem == glass::Problem::Failed);
    CHECK(glass::parse_status(0, "{\"setting\":\"full\",\"macos\":\"glass\"}").problem == glass::Problem::Failed);
    CHECK(glass::parse_status(0, "{\"setting\":\"full\",\"macos\":\"full\",\"simulators\":-1}").problem == glass::Problem::Failed);
    CHECK(glass::parse_status(0, "{\"setting\":\"full\",\"macos\":\"full\",\"simulators\":\"3\"}").problem == glass::Problem::Failed);
    CHECK(glass::parse_status(1, status_line("full", "full")).problem == glass::Problem::Failed);
    // more reduced than there are is clamped
    CHECK_EQ(glass::parse_status(0, status_line("full", "full", 1, 5)).status.simulators_reduced, 1);
}

static void test_parse_set() {
    auto r = glass::parse_set(0, "macOS: reduceTransparency false\n" + status_line("full", "full") + "\n");
    CHECK(r.problem == glass::Problem::None);
    CHECK(r.have_status);
    CHECK_EQ(r.status.setting, std::string("full"));
    r = glass::parse_set(0, "done\n");
    CHECK(r.problem == glass::Problem::None);
    CHECK(!r.have_status);
    CHECK(glass::parse_set(199, "").problem == glass::Problem::NoWsmg);
    CHECK(glass::parse_set(255, "").problem == glass::Problem::Unreachable);
    CHECK(glass::parse_set(2, "wsmg: unknown command: glass").problem == glass::Problem::OldPayload);
    r = glass::parse_set(1, "defaults: could not write\n");
    CHECK(r.problem == glass::Problem::Failed);
    CHECK_EQ(r.detail, std::string("defaults: could not write"));
    // exit 1: the setting file could not be saved; the JSON line still comes last
    r = glass::parse_set(1, "wsmg glass: could not save the setting\n" + status_line("full", "full") + "\n");
    CHECK(r.problem == glass::Problem::Failed);
    CHECK_EQ(r.detail, std::string("wsmg glass: could not save the setting"));
    r = glass::parse_status(1, "wsmg glass: could not save the setting\n" + status_line("full", "full") + "\n");
    CHECK(r.problem == glass::Problem::Failed);
    CHECK_EQ(r.detail, std::string("wsmg glass: could not save the setting"));
    // macos unknown (a fresh Mac, the key absent) is no mismatch: the note says what the setting is
    glass::Settings full;
    CHECK(glass::connect_action(full, glass::parse_status(0, status_line("full", "unknown"))).empty());
    const std::string fresh = glass::view_json(full, glass::parse_status(0, status_line("full", "unknown", 0, 0)), true, "full", false);
    CHECK(has(fresh, "\"pending\":false"));
    CHECK(has(fresh, "macOS has full visual effects (Liquid Glass)."));
}

static void test_connect_action() {
    glass::Settings s;   // full
    CHECK_EQ(glass::connect_action(s, glass::parse_status(0, status_line("reduced", "reduced"))), std::string("full"));
    CHECK_EQ(glass::connect_action(s, glass::parse_status(0, status_line("full", "reduced"))), std::string());   // the setting matches
    CHECK_EQ(glass::connect_action(s, glass::parse_status(2, "usage")), std::string());
    CHECK_EQ(glass::connect_action(s, glass::parse_status(255, "")), std::string());
    s.transparency = "reduced";
    CHECK_EQ(glass::connect_action(s, glass::parse_status(0, status_line("full", "full"))), std::string("reduced"));
}

// A Mac whose transparency the fake `wsmg glass` sets.
struct FakeGuest {
    bool up = true;
    std::string setting = "reduced", macos = "reduced";
    int sims = 2;
    int status_rc = 0, set_rc = 0;
    std::string status_out;   // overrides the JSON when set
    std::vector<std::string> commands;
    std::string saved;
    std::vector<std::string> log;

    std::string line() const { return status_line(setting, macos, sims, setting == "reduced" ? sims : 0); }
    glass::Controller make(glass::Settings s = {}) {
        return glass::Controller(
            s,
            [this](const std::string& cmd, std::string& out, uint32_t timeout_ms) {
                commands.push_back(cmd);
                CHECK(timeout_ms >= 10000 && timeout_ms <= 60000);
                if (cmd == glass::status_command()) {
                    out = status_out.empty() ? "Setting: " + setting + "\n" + line() + "\n" : status_out;
                    return status_rc;
                }
                if (cmd == glass::set_command("full") || cmd == glass::set_command("reduced")) {
                    if (set_rc == 0) {
                        setting = macos = cmd == glass::set_command("full") ? "full" : "reduced";
                        out = "done\n" + line() + "\n";
                    } else {
                        out = "wsmg glass: something failed\n";
                    }
                    return set_rc;
                }
                CHECK(false);
                return 1;
            },
            [this] { return up; }, [this](const std::string& j) { saved = j; },
            [this](const std::string& l) { log.push_back(l); });
    }
    size_t sets() const {
        size_t n = 0;
        for (const auto& c : commands) n += c != glass::status_command();
        return n;
    }
};

static void test_controller_connect_applies() {
    FakeGuest g;   // an old WSM forced reduced; the default setting is full
    auto c = g.make();
    c.on_guest_ready();
    CHECK_EQ(g.sets(), size_t(1));
    CHECK_EQ(g.setting, std::string("full"));
    CHECK_EQ(g.log.size(), size_t(1));
    CHECK(has(g.log[0], "set to full (was reduced, the WSM setting)"));
    CHECK(g.saved.empty());   // nothing to save at connect
    std::string js = c.get();
    CHECK(has(js, "\"setting\":\"full\""));
    CHECK(has(js, "\"guest\":" + status_line("full", "full", 2, 0)));
    CHECK(has(js, "\"pending\":false"));
    CHECK(has(js, "\"problem\":\"none\""));
    CHECK(has(js, "macOS has full visual effects (Liquid Glass)."));
    // a reconnect: nothing to change
    c.on_guest_ready();
    CHECK_EQ(g.sets(), size_t(1));
}

static void test_controller_post() {
    FakeGuest g;
    g.setting = g.macos = "full";
    auto c = g.make();
    std::string js;
    CHECK_EQ(c.post("{\"transparency\":\"reduced\"}", js), 200);
    CHECK_EQ(g.saved, std::string("{\"transparency\":\"reduced\"}"));
    CHECK_EQ(g.setting, std::string("reduced"));
    CHECK_EQ(g.sets(), size_t(1));
    CHECK_EQ(g.commands.size(), size_t(1));   // the set's own status line answers: no extra read
    CHECK(has(js, "\"setting\":\"reduced\""));
    CHECK(has(js, "\"guest\":{\"setting\":\"reduced\",\"macos\":\"reduced\",\"simulators\":2,\"simulators_reduced\":2}"));
    CHECK(has(js, "\"pending\":false"));
    CHECK(has(js, "\"problem\":\"none\""));
    CHECK(has(g.log[0], "set to reduced"));
    // macOS keeps reduceTransparency against the setting: the note says how to fix it by hand
    g.macos = "full";
    CHECK(has(c.get(), "macOS kept Reduce Transparency off"));
    // macOS shuts down: the last known guest setting matches, nothing pending
    g.up = false;
    js = c.get();
    CHECK(has(js, "\"guest\":null"));
    CHECK(has(js, "\"problem\":\"not_running\""));
    CHECK(has(js, "\"pending\":false"));
    CHECK(has(js, "\"note\":\"macOS is not running.\""));
}

static void test_controller_pending_then_connect() {
    FakeGuest g;
    g.up = false;
    g.setting = g.macos = "full";
    auto c = g.make();
    std::string js = c.get();
    CHECK(has(js, "\"pending\":false"));   // nothing known, nothing chosen: the default
    CHECK_EQ(c.post("{\"transparency\":\"reduced\"}", js), 200);
    CHECK(g.commands.empty());
    CHECK(has(js, "\"pending\":true"));
    CHECK(has(js, "\"guest\":null"));
    CHECK(has(js, "When it next starts, WSM sets reduced transparency."));
    g.up = true;
    c.on_guest_ready();
    CHECK_EQ(g.setting, std::string("reduced"));
    CHECK_EQ(g.sets(), size_t(1));
    CHECK(has(c.get(), "\"pending\":false"));
    // a guest that already has it: the POST still sets it (the user's choice), no harm
    CHECK_EQ(c.post("{\"transparency\":\"reduced\"}", js), 200);
    CHECK_EQ(g.sets(), size_t(2));
}

static void test_controller_failures() {
    std::string js;
    // bad bodies
    FakeGuest b;
    auto cb = b.make();
    CHECK_EQ(cb.post("{\"transparency\":\"off\"}", js), 400);
    CHECK(has(js, "\"ok\":false"));
    CHECK(b.saved.empty());
    CHECK(b.commands.empty());

    // the set fails: reported, logged, pending
    FakeGuest f;
    f.setting = f.macos = "full";
    f.set_rc = 1;
    auto cf = f.make();
    CHECK_EQ(cf.get().find("\"pending\":false") != std::string::npos, true);
    CHECK_EQ(cf.post("{\"transparency\":\"reduced\"}", js), 200);
    CHECK(has(js, "\"problem\":\"failed\""));
    CHECK(has(js, "\"pending\":true"));
    CHECK(has(js, "WSM tries again when macOS next starts"));
    CHECK_EQ(f.log.size(), size_t(1));
    CHECK(has(f.log[0], "failed: failed (wsmg glass: something failed)"));

    // an older payload: no change attempted at connect
    FakeGuest o;
    o.status_rc = 2;
    o.status_out = "wsmg: unknown command: glass\n";
    auto co = o.make();
    co.on_guest_ready();
    CHECK_EQ(o.sets(), size_t(0));
    js = co.get();
    CHECK(has(js, "\"problem\":\"old_payload\""));
    CHECK(has(js, "run a guest update"));
    CHECK(has(js, "\"guest\":null"));

    // no wsmg at all
    FakeGuest n;
    n.status_rc = 199;
    n.status_out = " ";
    auto cn = n.make();
    CHECK(has(cn.get(), "\"problem\":\"no_wsmg\""));
}

// SIP's fake guest, for the combined API: SIP on, not chosen (the informed-choice rule: only GET reads it).
static sip::Controller sip_controller(std::vector<std::string>& cmds, std::string& saved, bool& up) {
    return sip::Controller(
        sip::Settings{},
        [&cmds](const std::string& cmd, std::string& out, uint32_t) {
            cmds.push_back(cmd);
            if (cmd == sip::status_command()) {
                out = "{\"opencore\":true,\"configured\":\"on\",\"configured_value\":\"0x00000000\",\"running\":\"on\","
                      "\"running_value\":\"0x00000000\",\"restart_needed\":false,\"csrutil\":\"enabled\"}\n";
                return 0;
            }
            out = "done\n";
            return 0;
        },
        [&up] { return up; }, [&saved](const std::string& j) { saved = j; }, [](const std::string&) {});
}

static void test_combined_api() {
    std::vector<std::string> sip_cmds;
    std::string sip_saved;
    bool sip_up = true;
    auto sc = sip_controller(sip_cmds, sip_saved, sip_up);
    FakeGuest g;
    g.setting = g.macos = "full";
    auto gc = g.make();
    std::string js;
    CHECK_EQ(glass::handle_settings("GET", "", sc, gc, js), 200);
    mj::Value v;
    CHECK(mj::parse(js, v) && v.is_obj());
    CHECK_EQ(v.str("sip"), std::string("off"));   // the SIP object as before
    CHECK(v.get("sip_acknowledged") && v.get("restart_needed"));
    const mj::Value* t = v.get("transparency");
    CHECK(t && t->is_obj());
    if (t) {
        CHECK_EQ(t->str("setting"), std::string("full"));
        CHECK_EQ(t->str("problem"), std::string("none"));
        CHECK(t->get("guest") && t->get("guest")->is_obj());
    }
    // a transparency POST: 200 with the whole object, SIP untouched
    CHECK_EQ(glass::handle_settings("POST", "{\"transparency\":\"reduced\"}", sc, gc, js), 200);
    CHECK(mj::parse(js, v) && v.is_obj());
    CHECK_EQ(v.str("sip"), std::string("off"));
    CHECK_EQ(v.get("transparency")->str("setting"), std::string("reduced"));
    CHECK(sip_saved.empty());
    CHECK_EQ(g.saved, std::string("{\"transparency\":\"reduced\"}"));
    // a SIP POST works as before and carries transparency too
    CHECK_EQ(glass::handle_settings("POST", "{\"sip\":\"off\"}", sc, gc, js), 200);
    CHECK(mj::parse(js, v) && v.is_obj());
    CHECK(v.boolean("sip_acknowledged", false));
    CHECK_EQ(v.get("transparency")->str("setting"), std::string("reduced"));
    CHECK_EQ(sip_saved, std::string("{\"sip\":\"off\",\"sip_acknowledged\":true}"));
    // bad bodies
    CHECK_EQ(glass::handle_settings("POST", "{\"sip\":\"maybe\"}", sc, gc, js), 400);
    CHECK(has(js, "\"ok\":false"));
    CHECK_EQ(glass::handle_settings("POST", "{\"transparency\":\"on\"}", sc, gc, js), 400);
    CHECK(has(js, "\"ok\":false"));
    CHECK_EQ(glass::handle_settings("POST", "{\"sip\":\"on\",\"transparency\":\"full\"}", sc, gc, js), 400);
    CHECK(has(js, "transparency"));
    CHECK_EQ(glass::handle_settings("POST", "", sc, gc, js), 400);
    CHECK_EQ(gc.settings().transparency, std::string("reduced"));
    CHECK_EQ(sc.settings().sip, std::string("off"));
}

// `wsm glass` against a wsmd made of the two controllers.
struct FakeDaemon {
    std::vector<std::string> sip_cmds;
    std::string sip_saved;
    bool sip_up = true;
    sip::Controller sc = sip_controller(sip_cmds, sip_saved, sip_up);
    FakeGuest guest;
    glass::Controller gc = guest.make();
    int force_code = 200;
    std::string force_body;
    std::string last_method, last_body;
    glass::cli::DaemonCall fn() {
        return [this](const std::string& method, const std::string& path, const std::string& body, std::string& out) {
            last_method = method;
            last_body = body;
            if (force_code != 200) { out = force_code > 0 ? "{\"ok\":false,\"error\":\"nope\"}" : ""; return force_code; }
            if (!force_body.empty()) { out = force_body; return 200; }
            if (path != "/api/settings/macos") return 404;
            sip_up = guest.up;
            return glass::handle_settings(method, body, sc, gc, out);
        };
    }
};

static int run(FakeDaemon& d, std::vector<std::string> args, std::string* out = nullptr, std::string* err = nullptr) {
    std::ostringstream o, e;
    const int rc = glass::cli::glass_command(args, d.fn(), o, e);
    if (out) *out = o.str();
    if (err) *err = e.str();
    return rc;
}

static void test_cli() {
    FakeDaemon d;   // the guest still reduced (an old WSM), the setting full, no connect yet
    std::string out, err;
    CHECK_EQ(run(d, {}, &out), 0);
    CHECK_EQ(d.last_method, std::string("GET"));
    CHECK(has(out, "Visual effects (Liquid Glass and transparency): on (full)\n"));
    CHECK(has(out, "macOS: reduced transparency\n"));
    CHECK(has(out, "WSM sets full visual effects (Liquid Glass) when macOS next starts"));
    CHECK(has(out, "Simulator devices: 2, 2 with reduced transparency\n"));
    CHECK(!has(out, "reopened"));
    CHECK_EQ(run(d, {"on"}, &out), 0);
    CHECK_EQ(d.last_method, std::string("POST"));
    CHECK_EQ(d.last_body, std::string("{\"transparency\":\"full\"}"));
    CHECK(has(out, "macOS: full (Liquid Glass)\n"));
    CHECK(has(out, "Simulator devices: 2, 0 with reduced transparency\n"));
    CHECK(has(out, "macOS apps pick it up when they are reopened (or log out and in); simulator apps when relaunched.\n"));
    CHECK_EQ(run(d, {"off"}, &out), 0);
    CHECK_EQ(d.last_body, std::string("{\"transparency\":\"reduced\"}"));
    CHECK(has(out, "): off (reduced transparency)\n"));
    CHECK_EQ(run(d, {"full"}, &out), 0);   // alias
    CHECK_EQ(d.last_body, std::string("{\"transparency\":\"full\"}"));
    CHECK_EQ(run(d, {"status", "--json"}, &out), 0);
    CHECK_EQ(out.substr(0, 40), std::string("{\"setting\":\"full\",\"guest\":{\"setting\":\"fu"));
    mj::Value v;
    CHECK(mj::parse(out.substr(0, out.size() - 1), v) && v.is_obj() && v.get("guest")->num("simulators", -1) == 2);
    d.guest.up = false;
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(has(out, "macOS: not running\n"));
    CHECK_EQ(run(d, {"off"}, &out), 0);
    CHECK(has(out, "When it next starts, WSM sets reduced transparency."));
    CHECK(!has(out, "reopened"));
    // usage
    CHECK_EQ(run(d, {"glassy"}, nullptr, &err), 2);
    CHECK(has(err, "usage: wsm glass"));
    CHECK_EQ(run(d, {"on", "off"}), 2);
    // wsmd down, refusing, or too old to know the setting
    d.force_code = 0;
    CHECK_EQ(run(d, {"status"}, nullptr, &err), 4);
    CHECK(has(err, "wsmd is not running"));
    d.force_code = 400;
    CHECK_EQ(run(d, {"on"}, nullptr, &err), 4);
    CHECK(has(err, "nope"));
    d.force_code = 200;
    d.force_body = "{\"ok\":true,\"sip\":\"off\"}";
    CHECK_EQ(run(d, {"status"}, nullptr, &err), 4);
    CHECK(has(err, "older than wsm"));
    // a guest problem: exit 1 with the note
    FakeDaemon p;
    p.guest.status_rc = 2;
    p.guest.status_out = "wsmg: unknown command: glass\n";
    p.guest.set_rc = 2;
    CHECK_EQ(run(p, {"status"}, &out), 1);
    CHECK(has(out, "run a guest update"));
    CHECK_EQ(run(p, {"on"}, &out), 1);
    CHECK(!has(out, "reopened"));
}

int main() {
    test_settings_json();
    test_shared_file();
    test_parse_request();
    test_commands();
    test_parse_status();
    test_parse_set();
    test_connect_action();
    test_controller_connect_applies();
    test_controller_post();
    test_controller_pending_then_connect();
    test_controller_failures();
    test_combined_api();
    test_cli();
    return finish("wsm_glass_settings_tests");
}
