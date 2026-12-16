// Tests for the macOS SIP setting (src/wsm-runtime/include/wsm/macos_sip.hpp): settings (de)serialization, the POST
// body, the guest's answers to `wsmg sip status --json | on | off`, the informed-choice rule, the connect-time apply,
// the API's JSON and `wsm sip` against a fake guest and a fake wsmd.
#include <sstream>

#include "test_util.hpp"
#include "wsm/macos_sip.hpp"

using namespace wsm::runtime;

static const char* kStatusOff =
    "{\"opencore\":true,\"configured\":\"off\",\"configured_value\":\"0x00000067\",\"running\":\"off\",\"running_value\":\"0x00000067\","
    "\"restart_needed\":false,\"csrutil\":\"System Integrity Protection status: disabled.\"}";

static std::string status_line(const std::string& configured, const std::string& running) {
    const auto val = [](const std::string& m) { return m == "off" ? "0x00000067" : m == "on" ? "0x00000000" : "0x00000002"; };
    return "{\"opencore\":true,\"configured\":\"" + configured + "\",\"configured_value\":\"" + val(configured) + "\",\"running\":\"" +
           running + "\",\"running_value\":\"" + val(running) + "\",\"restart_needed\":" + (configured != running ? "true" : "false") +
           ",\"csrutil\":\"System Integrity Protection status: " + (running == "on" ? "enabled" : "disabled") + ".\"}";
}

static void test_settings_json() {
    sip::Settings s;
    CHECK_EQ(s.sip, std::string("off"));
    CHECK(!s.acknowledged);
    CHECK_EQ(sip::settings_json(s), std::string("{\"sip\":\"off\",\"sip_acknowledged\":false}"));
    sip::Settings t;
    CHECK_EQ(sip::merge_settings(t, "{\"sip\":\"on\",\"sip_acknowledged\":true}"), std::string());
    CHECK_EQ(t.sip, std::string("on"));
    CHECK(t.acknowledged);
    CHECK_EQ(sip::settings_json(t), std::string("{\"sip\":\"on\",\"sip_acknowledged\":true}"));
    // round trip
    sip::Settings u;
    CHECK_EQ(sip::merge_settings(u, sip::settings_json(t)), std::string());
    CHECK_EQ(u.sip, t.sip);
    CHECK_EQ(u.acknowledged, t.acknowledged);
    // bad files leave the settings alone
    sip::Settings w = t;
    CHECK(!sip::merge_settings(w, "{\"sip\":\"maybe\"}").empty());
    CHECK(!sip::merge_settings(w, "{\"sip_acknowledged\":\"yes\"}").empty());
    CHECK(!sip::merge_settings(w, "{\"sip\":\"off\",\"other\":1}").empty());
    CHECK(!sip::merge_settings(w, "not json").empty());
    CHECK(!sip::merge_settings(w, "[]").empty());
    CHECK_EQ(w.sip, std::string("on"));
    CHECK(w.acknowledged);
    // the file also holds the visual effects setting (macos_glass.hpp): SIP skips it, whatever its value
    sip::Settings x;
    CHECK_EQ(sip::merge_settings(x, "{\"sip\":\"on\",\"sip_acknowledged\":true,\"transparency\":\"reduced\"}"), std::string());
    CHECK_EQ(x.sip, std::string("on"));
    CHECK(x.acknowledged);
    CHECK_EQ(sip::merge_settings(x, "{\"transparency\":\"bogus\"}"), std::string());
    CHECK_EQ(x.sip, std::string("on"));
    // a partial file keeps the rest
    sip::Settings p;
    CHECK_EQ(sip::merge_settings(p, "{\"sip_acknowledged\":true}"), std::string());
    CHECK_EQ(p.sip, std::string("off"));
    CHECK(p.acknowledged);
}

static void test_parse_request() {
    std::string m;
    CHECK_EQ(sip::parse_request("{\"sip\":\"on\"}", m), std::string());
    CHECK_EQ(m, std::string("on"));
    CHECK_EQ(sip::parse_request(" { \"sip\" : \"off\" } ", m), std::string());
    CHECK_EQ(m, std::string("off"));
    m = "unchanged";
    CHECK(!sip::parse_request("", m).empty());
    CHECK(!sip::parse_request("on", m).empty());
    CHECK(!sip::parse_request("{}", m).empty());
    CHECK(!sip::parse_request("{\"sip\":\"ON\"}", m).empty());
    CHECK(!sip::parse_request("{\"sip\":\"custom\"}", m).empty());
    CHECK(!sip::parse_request("{\"sip\":true}", m).empty());
    CHECK(!sip::parse_request("{\"sip\":\"on\",\"sip_acknowledged\":false}", m).empty());
    CHECK(!sip::parse_request("{\"sip\":\"on\"} x", m).empty());
    CHECK_EQ(m, std::string("unchanged"));
}

static void test_commands() {
    CHECK_EQ(sip::status_command(), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" sip status --json"));
    CHECK_EQ(sip::set_command("off"), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" sip off"));
    CHECK_EQ(sip::set_command("on"), std::string("[ -x \"$HOME/bin/wsmg\" ] || exit 199; \"$HOME/bin/wsmg\" sip on"));
    CHECK_EQ(sip::set_command("on; reboot"), std::string());
    CHECK_EQ(sip::set_command(""), std::string());
}

static void test_parse_status() {
    auto r = sip::parse_status(0, std::string("Warning: Permanently added host\n") + status_line("off", "on") + "\n");
    CHECK(r.problem == sip::Problem::None);
    CHECK(r.have_status);
    CHECK(r.status.opencore);
    CHECK_EQ(r.status.configured, std::string("off"));
    CHECK_EQ(r.status.configured_value, std::string("0x00000067"));
    CHECK_EQ(r.status.running, std::string("on"));
    CHECK_EQ(r.status.running_value, std::string("0x00000000"));
    CHECK(r.status.restart_needed);
    CHECK_EQ(r.status.csrutil, std::string("System Integrity Protection status: enabled."));
    CHECK_EQ(sip::guest_json(r.status),
             std::string("{\"opencore\":true,\"configured\":\"off\",\"configured_value\":\"0x00000067\",\"running\":\"on\","
                         "\"running_value\":\"0x00000000\",\"restart_needed\":true,\"csrutil\":\"System Integrity Protection status: enabled.\"}"));
    // running unknown is fine
    r = sip::parse_status(0, "{\"opencore\":true,\"configured\":\"custom\",\"configured_value\":\"0x00000002\",\"running\":\"unknown\",\"running_value\":\"\",\"restart_needed\":false,\"csrutil\":\"\"}\r\n");
    CHECK(r.problem == sip::Problem::None);
    CHECK_EQ(r.status.configured, std::string("custom"));
    CHECK_EQ(r.status.running, std::string("unknown"));
    // no OpenCore: exit 8 with its JSON
    r = sip::parse_status(8, "{\"opencore\":false,\"error\":\"no OpenCore config.plist found\"}\n");
    CHECK(r.problem == sip::Problem::NoOpenCore);
    CHECK(r.have_status);
    CHECK(!r.status.opencore);
    CHECK_EQ(r.detail, std::string("no OpenCore config.plist found"));
    CHECK_EQ(sip::guest_json(r.status), std::string("{\"opencore\":false,\"error\":\"no OpenCore config.plist found\"}"));
    // exit 8 without JSON
    r = sip::parse_status(8, "wsm-sip: no OpenCore\n");
    CHECK(r.problem == sip::Problem::NoOpenCore);
    CHECK(!r.have_status);
    // no sudo, no wsmg, a broken payload, ssh gone
    CHECK(sip::parse_status(3, "sudo: a password is required\n").problem == sip::Problem::NoSudo);
    CHECK(sip::parse_status(199, "").problem == sip::Problem::NoWsmg);
    CHECK(sip::parse_status(127, "wsmg: missing file\n").problem == sip::Problem::NoWsmg);
    CHECK(sip::parse_status(255, "").problem == sip::Problem::Unreachable);
    CHECK(sip::parse_status(-1, "").problem == sip::Problem::Unreachable);
    // an older payload: wsm-sip.sh's usage error, or wsmg's own usage text
    r = sip::parse_status(2, "wsm-sip: unknown argument status\n");
    CHECK(r.problem == sip::Problem::OldPayload);
    CHECK_EQ(r.detail, std::string("wsm-sip: unknown argument status"));
    CHECK(sip::parse_status(64, "usage: wsmg ...\n").problem == sip::Problem::OldPayload);
    CHECK(sip::parse_status(0, "wsm-sip: configured csr-active-config: ZwAAAA==\n").problem == sip::Problem::OldPayload);
    // JSON that is not the contract
    CHECK(sip::parse_status(0, "{\"opencore\":true,\"configured\":\"maybe\",\"running\":\"on\"}").problem == sip::Problem::Failed);
    CHECK(sip::parse_status(0, "{\"opencore\":true,\"configured\":\"on\",\"configured_value\":\"0x1;rm\",\"running\":\"on\"}").problem == sip::Problem::Failed);
    CHECK(sip::parse_status(1, kStatusOff).problem == sip::Problem::Failed);
    // control characters from the guest never reach JSON or the log raw
    r = sip::parse_status(8, "{\"opencore\":false,\"error\":\"a\\u0007b\\nc\"}");
    CHECK_EQ(r.detail, std::string("a b c"));
}

static void test_parse_set() {
    CHECK(sip::parse_set(0, "SIP off is set for the next boot\n").problem == sip::Problem::None);
    CHECK(sip::parse_set(8, "").problem == sip::Problem::NoOpenCore);
    auto r = sip::parse_set(9, "wsm-sip: editing failed; the original was put back\n");
    CHECK(r.problem == sip::Problem::EditFailed);
    CHECK_EQ(r.detail, std::string("wsm-sip: editing failed; the original was put back"));
    CHECK(sip::parse_set(3, "").problem == sip::Problem::NoSudo);
    CHECK(sip::parse_set(199, "").problem == sip::Problem::NoWsmg);
    CHECK(sip::parse_set(2, "wsm-sip: unknown argument off").problem == sip::Problem::OldPayload);
    CHECK(sip::parse_set(255, "").problem == sip::Problem::Unreachable);
    CHECK(sip::parse_set(1, "boom").problem == sip::Problem::Failed);
}

static void test_connect_action() {
    sip::Settings s;   // off, not acknowledged
    const auto on = sip::parse_status(0, status_line("on", "on"));
    CHECK_EQ(sip::connect_action(s, on), std::string());   // the informed-choice rule
    s.acknowledged = true;
    CHECK_EQ(sip::connect_action(s, on), std::string("off"));
    CHECK_EQ(sip::connect_action(s, sip::parse_status(0, status_line("off", "on"))), std::string());   // already configured
    CHECK_EQ(sip::connect_action(s, sip::parse_status(0, status_line("custom", "custom"))), std::string());   // a hand-set value stays
    CHECK_EQ(sip::connect_action(s, sip::parse_status(8, "{\"opencore\":false,\"error\":\"x\"}")), std::string());
    CHECK_EQ(sip::connect_action(s, sip::parse_status(2, "usage")), std::string());
    s.sip = "on";
    CHECK_EQ(sip::connect_action(s, sip::parse_status(0, status_line("off", "off"))), std::string("on"));
}

// A Mac whose OpenCore config the fake `wsmg sip` edits.
struct FakeGuest {
    bool up = true;
    std::string configured = "on", running = "on";
    int status_rc = 0, set_rc = 0;
    std::string status_out;   // overrides the JSON when set
    std::vector<std::string> commands;
    std::string saved;
    std::vector<std::string> log;

    sip::Controller make(sip::Settings s = {}) {
        return sip::Controller(
            s,
            [this](const std::string& cmd, std::string& out, uint32_t timeout_ms) {
                commands.push_back(cmd);
                CHECK(timeout_ms >= 30000 && timeout_ms <= 60000);
                if (cmd == sip::status_command()) {
                    out = status_out.empty() ? status_line(configured, running) + "\n" : status_out;
                    return status_rc;
                }
                if (cmd == sip::set_command("on") || cmd == sip::set_command("off")) {
                    if (set_rc == 0) { configured = cmd == sip::set_command("on") ? "on" : "off"; out = "done\n"; }
                    else out = "wsm-sip: editing failed; the original was put back\n";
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
        for (const auto& c : commands) n += c != sip::status_command();
        return n;
    }
};

static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

static void test_controller_informed_choice() {
    FakeGuest g;   // macOS has SIP on, the default setting is off, the user has not chosen
    auto c = g.make();
    c.on_guest_ready();
    CHECK(g.commands.empty());   // not even a read
    std::string js = c.get();    // the dialog: a live read, no change
    CHECK_EQ(g.sets(), size_t(0));
    CHECK(has(js, "\"sip\":\"off\""));
    CHECK(has(js, "\"sip_acknowledged\":false"));
    CHECK(has(js, "\"guest\":{\"opencore\":true,\"configured\":\"on\""));
    CHECK(has(js, "\"pending\":false"));
    CHECK(has(js, "\"restart_needed\":false"));
    CHECK(has(js, "\"problem\":\"\""));
    CHECK(has(js, "choose On or Off"));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":false,\"pending\":false}"));
    CHECK(g.log.empty());
    CHECK(g.saved.empty());
}

static void test_controller_post_applies() {
    FakeGuest g;
    auto c = g.make();
    std::string js;
    CHECK_EQ(c.post("{\"sip\":\"off\"}", js), 200);
    CHECK_EQ(g.saved, std::string("{\"sip\":\"off\",\"sip_acknowledged\":true}"));
    CHECK_EQ(g.configured, std::string("off"));
    CHECK_EQ(g.sets(), size_t(1));
    CHECK(has(js, "\"sip_acknowledged\":true"));
    CHECK(has(js, "\"configured\":\"off\""));
    CHECK(has(js, "\"running\":\"on\""));
    CHECK(has(js, "\"restart_needed\":true"));
    CHECK(has(js, "\"pending\":false"));
    CHECK(has(js, "Fully shut down and start macOS to apply"));
    CHECK_EQ(g.log.size(), size_t(1));
    CHECK(has(g.log[0], "set to off"));
    CHECK(has(g.log[0], "was on"));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":true,\"pending\":false}"));
    // the same choice again: nothing to change
    CHECK_EQ(c.post("{\"sip\":\"off\"}", js), 200);
    CHECK_EQ(g.sets(), size_t(1));
    // macOS shuts down: no restart is due any more, the setting is known to be in place
    g.up = false;
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":false,\"pending\":false}"));
    js = c.get();
    CHECK(has(js, "\"guest\":null"));
    CHECK(has(js, "\"problem\":\"not_running\""));
    // a full start: the new boot runs with off; the connect changes nothing
    g.up = true;
    g.running = "off";
    c.on_guest_ready();
    CHECK_EQ(g.sets(), size_t(1));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":false,\"pending\":false}"));
    CHECK(has(c.get(), "SIP is off in macOS."));
}

static void test_controller_bad_post() {
    FakeGuest g;
    auto c = g.make();
    std::string js;
    CHECK_EQ(c.post("{\"sip\":\"disable\"}", js), 400);
    CHECK(has(js, "\"ok\":false"));
    CHECK_EQ(c.post("off", js), 400);
    CHECK(g.saved.empty());
    CHECK(g.commands.empty());
    CHECK(!c.settings().acknowledged);
}

static void test_controller_pending_then_connect() {
    FakeGuest g;
    g.up = false;
    auto c = g.make();
    std::string js;
    CHECK_EQ(c.post("{\"sip\":\"off\"}", js), 200);
    CHECK(g.commands.empty());
    CHECK(has(js, "\"pending\":true"));
    CHECK(has(js, "\"guest\":null"));
    CHECK(has(js, "When it next starts, WSM sets SIP off"));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":false,\"pending\":true}"));
    // macOS starts with SIP on: the connect applies off, once
    g.up = true;
    c.on_guest_ready();
    CHECK_EQ(g.configured, std::string("off"));
    CHECK_EQ(g.sets(), size_t(1));
    CHECK_EQ(g.log.size(), size_t(1));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":true,\"pending\":false}"));
    c.on_guest_ready();   // a reconnect of the same boot
    CHECK_EQ(g.sets(), size_t(1));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":true,\"pending\":false}"));
}

static void test_controller_custom_and_failures() {
    FakeGuest g;
    g.configured = g.running = "custom";
    sip::Settings s;
    s.acknowledged = true;
    auto c = g.make(s);
    c.on_guest_ready();   // a hand-set value is left alone at connect
    CHECK_EQ(g.sets(), size_t(0));
    CHECK(has(c.get(), "custom SIP value"));
    CHECK_EQ(c.event_json(), std::string("{\"restart_needed\":false,\"pending\":false}"));
    std::string js;
    CHECK_EQ(c.post("{\"sip\":\"on\"}", js), 200);   // an explicit choice replaces it
    CHECK_EQ(g.configured, std::string("on"));

    // the edit fails: the problem is reported, logged, and the setting stays pending
    FakeGuest f;
    f.set_rc = 9;
    auto d = f.make();
    CHECK_EQ(d.post("{\"sip\":\"off\"}", js), 200);
    CHECK(has(js, "\"problem\":\"edit_failed\""));
    CHECK(has(js, "\"pending\":true"));
    CHECK(has(js, "WSM tries again when macOS next starts"));
    CHECK_EQ(f.log.size(), size_t(1));
    CHECK(has(f.log[0], "failed: edit_failed"));

    // an older payload
    FakeGuest o;
    o.status_rc = 2;
    o.status_out = "wsm-sip: unknown argument status\n";
    auto e = o.make();
    CHECK_EQ(e.post("{\"sip\":\"off\"}", js), 200);
    CHECK_EQ(o.sets(), size_t(0));
    CHECK(has(js, "\"problem\":\"payload_too_old\""));
    CHECK(has(js, "run a guest update"));
    CHECK(has(js, "\"guest\":null"));

    // no OpenCore
    FakeGuest n;
    n.status_rc = 8;
    n.status_out = "{\"opencore\":false,\"error\":\"no OpenCore config.plist found\"}\n";
    auto h = n.make();
    js = h.get();
    CHECK(has(js, "\"guest\":{\"opencore\":false,\"error\":\"no OpenCore config.plist found\"}"));
    CHECK(has(js, "\"problem\":\"no_opencore\""));
}

// `wsm sip` against a wsmd made of a Controller.
struct FakeDaemon {
    FakeGuest guest;
    sip::Controller ctl = guest.make();
    int force_code = 200;
    std::string last_method, last_body;
    sip::cli::DaemonCall fn() {
        return [this](const std::string& method, const std::string& path, const std::string& body, std::string& out) {
            last_method = method;
            last_body = body;
            if (force_code != 200) { out = force_code > 0 ? "{\"ok\":false,\"error\":\"nope\"}" : ""; return force_code; }
            if (path != "/api/settings/macos") return 404;
            if (method == "POST") return ctl.post(body, out);
            out = ctl.get();
            return 200;
        };
    }
};

static int run(FakeDaemon& d, std::vector<std::string> args, std::string* out = nullptr, std::string* err = nullptr) {
    std::ostringstream o, e;
    const int rc = sip::cli::sip_command(args, d.fn(), o, e);
    if (out) *out = o.str();
    if (err) *err = e.str();
    return rc;
}

static void test_cli() {
    FakeDaemon d;
    std::string out, err;
    CHECK_EQ(run(d, {}, &out), 0);
    CHECK_EQ(d.last_method, std::string("GET"));
    CHECK(has(out, "SIP setting: off   (not chosen yet"));
    CHECK(has(out, "macOS: configured on (0x00000000), running on (0x00000000), restart needed: no"));
    CHECK_EQ(run(d, {"off"}, &out), 0);
    CHECK_EQ(d.last_method, std::string("POST"));
    CHECK_EQ(d.last_body, std::string("{\"sip\":\"off\"}"));
    CHECK(has(out, "SIP setting: off\n"));
    CHECK(has(out, "configured off (0x00000067), running on"));
    CHECK(has(out, "Fully shut down and start macOS to apply (wsm stop, then wsm start).\n"));
    CHECK_EQ(run(d, {"status", "--json"}, &out), 0);
    CHECK(has(out, "\"restart_needed\":true"));
    d.guest.up = false;
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(has(out, "macOS: not running"));
    // usage
    CHECK_EQ(run(d, {"disable"}, nullptr, &err), 2);
    CHECK(has(err, "usage: wsm sip"));
    CHECK_EQ(run(d, {"on", "off"}), 2);
    // wsmd down or refusing
    d.force_code = 0;
    CHECK_EQ(run(d, {"status"}, nullptr, &err), 4);
    CHECK(has(err, "wsmd is not running"));
    d.force_code = 400;
    CHECK_EQ(run(d, {"on"}, nullptr, &err), 4);
    CHECK(has(err, "nope"));
    // a guest problem: exit 1 with the note
    FakeDaemon p;
    p.guest.status_rc = 3;
    p.guest.status_out = "sudo: a password is required\n";
    CHECK_EQ(run(p, {"on"}, &out), 1);
    CHECK(has(out, "passwordless sudo"));
}

int main() {
    test_settings_json();
    test_parse_request();
    test_commands();
    test_parse_status();
    test_parse_set();
    test_connect_action();
    test_controller_informed_choice();
    test_controller_post_applies();
    test_controller_bad_post();
    test_controller_pending_then_connect();
    test_controller_custom_and_failures();
    test_cli();
    return finish("wsm_sip_settings_tests");
}
