// Tests for `wsm memory` (src/wsm-runtime/include/wsm/bus/memory_cli.hpp, docs/adaptive-memory.md) against a fake wsmd
// that answers like /api/settings/memory does (meminfo.hpp builds the same JSON).
#include <sstream>

#include "test_util.hpp"
#include "wsm/bus/bus_connect.hpp"
#include "wsm/bus/memory_cli.hpp"
#include "wsm/bus/meminfo.hpp"

using namespace wsm::bus;

struct FakeDaemon {
    int code = 200;
    mem::Settings s;
    std::string state = "{\"bus_open\":false,\"reported\":false}";
    std::string qmp;   // ",\"qmp\":{...}" as wsmd adds it, or nothing (an older wsmd)
    std::string last_method, last_body;

    mem::cli::DaemonCall fn() {
        return [this](const std::string& method, const std::string& path, const std::string& body, std::string& out) {
            last_method = method;
            last_body = body;
            if (code != 200) {
                out = code > 0 ? "{\"ok\":false,\"error\":\"release must be auto, off, trim or trim-reset\"}" : "";
                return code;
            }
            if (path != "/api/settings/memory") return 404;
            if (method == "POST") {
                std::string problem = mem::merge_settings(s, body);
                if (!problem.empty()) {
                    out = "{\"ok\":false,\"error\":" + wsm::runtime::mj::quote(problem) + "}";
                    return 400;
                }
            }
            std::string js = mem::settings_json(s);
            js.pop_back();
            out = "{\"ok\":true," + js.substr(1) + qmp + ",\"state\":" + state + "}";
            return 200;
        };
    }
};

static int run(FakeDaemon& d, std::vector<std::string> args, std::string* out = nullptr, std::string* err = nullptr) {
    std::ostringstream o, e;
    int rc = mem::cli::memory_command(args, d.fn(), o, e);
    if (out) *out = o.str();
    if (err) *err = e.str();
    return rc;
}

static std::string running_state(const mem::ReleaseCheck& c) {
    wsmbus_mem_guest g{};
    g.flags = WSMBUS_MEMF_ACTIVE | WSMBUS_MEMF_RELEASES;
    g.total_mib = 16384;
    g.used_mib = 3000;
    g.allowance_mib = 4024;
    g.balloon_mib = 12360;
    g.released_mib = 12360;
    std::strcpy(g.reason, "steady");
    mem::Settings s;
    s.release = "trim";
    const auto h = mem::make_host(s, 32768, 20000, 4200, 0);
    std::string js = mem::state_json(true, g, 100, h, s.release, c.json());
    return "{\"bus_open\":true," + js.substr(1);
}

// A macOS started with release off while the setting now says trim: status says the change waits for a restart.
static void test_started_with_other_release() {
    FakeDaemon d;
    d.s.release = "trim";
    wsmbus_mem_guest g{};
    const auto h = mem::make_host(d.s, 32768, 20000, 4200, 0, "off");
    d.state = "{\"bus_open\":true," + mem::state_json(true, g, 100, h, d.s.release).substr(1);
    CHECK(d.state.find("\"started_release\":\"off\"") != std::string::npos);
    std::string out;
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("started with release off; the change applies at its next start") != std::string::npos);
    const auto same = mem::make_host(d.s, 32768, 20000, 4200, 0, "trim");
    d.state = "{\"bus_open\":true," + mem::state_json(true, g, 100, same, d.s.release).substr(1);
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("started with release") == std::string::npos);
}

// Not connected: status says why (what DeviceHost::memory_json() puts under "bus").
static void test_not_connected_says_why() {
    FakeDaemon d;
    connect::State st;
    st.phase = connect::Phase::Opening;
    st.name = "wsm-default";
    st.object = "Local\\WSM.Bus.wsm-default.shm";
    st.error = 2;
    st.qemu_pid = 4242;
    st.own_session = 0;
    st.qemu_session = 1;
    d.state = "{\"bus_open\":false,\"reported\":false,\"bus\":" + connect::state_json(st) + "}";
    std::string out;
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("not connected") != std::string::npos);
    CHECK(out.find("why: Local\\WSM.Bus.wsm-default.shm not found: QEMU runs in Windows session 1, wsmd in session 0") != std::string::npos);
    d.state = "{\"bus_open\":false,\"reported\":false}";   // an older wsmd: no reason, no line
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("why:") == std::string::npos);
    CHECK(out.find("QMP") == std::string::npos);
    // QMP lost (the reims-ctl socket that moved to %TEMP%): said, and that the bus does not need it
    d.qmp = ",\"qmp\":{\"socket\":\"C:\\\\vm\\\\wsm-ctl.sock\",\"from\":\"expected\",\"reachable\":false,\"qemu_pid\":4242}";
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("QMP) does not answer at C:\\vm\\wsm-ctl.sock (expected); the bus does not need it") != std::string::npos);
    d.qmp = ",\"qmp\":{\"socket\":\"x\",\"from\":\"expected\",\"reachable\":false,\"qemu_pid\":0}";
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("QEMU is not running") != std::string::npos);
    d.qmp = ",\"qmp\":{\"socket\":\"x\",\"from\":\"own\",\"reachable\":true,\"qemu_pid\":7}";
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("QMP") == std::string::npos);
}

static void test_settings_commands() {
    FakeDaemon d;
    std::string out, err;
    CHECK_EQ(run(d, {"release", "trim"}, &out), 0);
    CHECK_EQ(d.last_method, std::string("POST"));
    CHECK_EQ(d.last_body, std::string("{\"release\":\"trim\"}"));
    CHECK_EQ(d.s.release, std::string("trim"));
    CHECK(out.find("release on Windows: trim") != std::string::npos);
    CHECK(out.find("not connected") != std::string::npos);

    CHECK_EQ(run(d, {"release", "discard"}, &out, &err), 4);    // wsmd refuses the private-RAM modes
    CHECK(err.find("release must be auto, off, trim or trim-reset") != std::string::npos);
    CHECK_EQ(d.s.release, std::string("trim"));

    CHECK_EQ(run(d, {"off"}), 0);
    CHECK(!d.s.adaptive);
    CHECK_EQ(run(d, {"on"}), 0);
    CHECK(d.s.adaptive);
    CHECK_EQ(run(d, {"limit", "6144"}), 0);
    CHECK_EQ(d.s.limit_mib, 6144u);
    CHECK_EQ(run(d, {"limit", "6g"}, nullptr, &err), 2);
    CHECK_EQ(run(d, {"limit", "100"}, nullptr, &err), 4);       // below 2 GB: wsmd says why
    CHECK(err.find("2048") != std::string::npos);
    CHECK_EQ(run(d, {"bogus"}, nullptr, &err), 2);
    CHECK(err.find("usage: wsm memory") != std::string::npos);
    CHECK_EQ(run(d, {"release"}, nullptr, &err), 2);

    CHECK_EQ(run(d, {"--json"}, &out), 0);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(out, v) && v.is_obj() && v.str("release") == "trim");

    d.code = -1;
    CHECK_EQ(run(d, {}, nullptr, &err), 4);
    CHECK(err.find("wsmd is not running") != std::string::npos);
}

static void test_status_and_verify() {
    FakeDaemon d;
    d.s.release = "trim";
    std::string out;
    CHECK_EQ(run(d, {"verify"}, &out), 3);                        // bus closed: nothing to judge
    CHECK(out.find("not open") != std::string::npos);

    mem::ReleaseCheck c;
    mem::HostSample h;
    h.t_ms = 0;
    h.qemu_ws_mib = 16000;
    h.pc_avail_mib = 9000;
    h.pc_commit_mib = 30000;
    c.add(h);
    h.t_ms = 1000;
    h.released_mib = 12360;
    h.qemu_ws_mib = 4200;
    h.pc_avail_mib = 20000;
    c.add(h);
    d.state = running_state(c);
    CHECK_EQ(run(d, {"verify"}, &out), 3);                        // measuring: it just moved
    CHECK(out.find("release check: measuring") != std::string::npos);
    h.t_ms = 9000;
    c.add(h);
    d.state = running_state(c);
    CHECK_EQ(run(d, {"verify"}, &out), 0);
    CHECK(out.find("release check: returned") != std::string::npos);
    CHECK(out.find("11800 MiB (95%)") != std::string::npos);
    CHECK(out.find("rose by:              11000 MiB") != std::string::npos);
    CHECK_EQ(run(d, {"verify", "--json"}, &out), 0);
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(out, v) && v.is_obj());
    CHECK_EQ(v.str("verdict"), std::string("returned"));
    CHECK(v.get("given_mib") && v.get("given_mib")->n == 12360);

    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("macOS: 3000 MiB in use, may use 4024 of 16384 MiB") != std::string::npos);
    CHECK(out.find("QEMU working set 4200 MiB") != std::string::npos);
    CHECK(out.find("release check: returned") != std::string::npos);

    // the pages stayed with Windows (release off, or another view holds them)
    h.t_ms = 10000;
    h.released_mib = 0;
    h.qemu_ws_mib = 16000;
    c.add(h);
    h.released_mib = 2048;
    c.add(h);
    h.t_ms = 20000;
    c.add(h);
    d.state = running_state(c);
    CHECK_EQ(run(d, {"verify"}, &out), 1);
    CHECK(out.find("release check: kept") != std::string::npos);
    CHECK(out.find("wsm memory release trim") != std::string::npos);
}

// A stale report: Windows trims QEMU toward the last use and says so; free-page hints are counted.
static void test_status_stale_trim_and_hints() {
    FakeDaemon d;
    std::string out;
    wsmbus_mem_guest g{};
    g.flags = WSMBUS_MEMF_ACTIVE | WSMBUS_MEMF_RELEASES;
    g.total_mib = 10240;
    g.used_mib = 3983;
    g.allowance_mib = 9216;
    g.headroom_mib = 1024;
    g.hinted_mib = 1536;
    mem::Settings s;
    mem::StaleTrim t;
    mem::StaleInput in;
    in.have_guest = true;
    in.g = g;
    in.qemu_ws_mib = 10900;
    t.step(in);
    in.age_ms = 20000;
    in.t_ms = 20000;
    t.step(in);
    const std::string js = mem::state_json(true, g, 20000, mem::make_host(s, 16384, 4000, 9876, 0), "trim-reset", "", t.json());
    d.state = "{\"bus_open\":true," + js.substr(1);
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("(report is stale)") != std::string::npos);
    CHECK(out.find("free-page hints: 1536 MiB") != std::string::npos);
    CHECK(out.find("macOS is not reporting: Windows trims QEMU toward its last use (not below 6691 MiB)") != std::string::npos);
    CHECK(out.find("trims while macOS was not reporting: 1 (last 10900 -> 9876 MiB)") != std::string::npos);
}

// release auto: what wsmd resolved it to is shown; wsmd's own "off" says why and how to try again.
static void test_auto_and_off_reason() {
    FakeDaemon d;
    std::string out;
    d.state = "{\"bus_open\":false,\"reported\":false,\"release\":\"trim-reset\",\"started_release\":\"trim-reset\"}";
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("release on Windows: auto (trim-reset)") != std::string::npos);
    CHECK(out.find("started with release") == std::string::npos);    // auto started as trim-reset: no change pending
    CHECK(out.find("turned release off") == std::string::npos);
    d.s.release = "off";
    d.s.off_reason = "the WSM bus did not open in 5 minutes";
    d.state = "{\"bus_open\":false,\"reported\":false,\"release\":\"off\",\"started_release\":\"trim-reset\"}";
    CHECK_EQ(run(d, {"status"}, &out), 0);
    CHECK(out.find("release on Windows: off   limit") != std::string::npos);
    CHECK(out.find("WSM turned release off: the WSM bus did not open in 5 minutes. `wsm memory release auto` tries again") != std::string::npos);
    CHECK(out.find("started with release trim-reset; the change applies at its next start") != std::string::npos);
    CHECK_EQ(run(d, {"release", "auto"}, &out), 0);
    CHECK(d.s.off_reason.empty());
    CHECK_EQ(d.last_body, std::string("{\"release\":\"auto\"}"));
}

int main() {
    test_auto_and_off_reason();
    test_settings_commands();
    test_status_and_verify();
    test_status_stale_trim_and_hints();
    test_started_with_other_release();
    test_not_connected_says_why();
    return finish("wsm_memory_cli_tests");
}
