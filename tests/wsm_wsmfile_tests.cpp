// Wsmfile (wsm.toml) tests: TOML reader, validator fixtures, [include] layering, diff/apply/rollback against a fake
// wsmd, export round trip, and that the JSON schema lists exactly the keys the validator knows.
// Linux:  g++ -std=c++20 -Wall -Wextra -Werror -Isrc/wsm-runtime/include tests/wsm_wsmfile_tests.cpp -o /tmp/t && /tmp/t .
// (argument: the repository root; default WSM_SOURCE_DIR from CMake)
#include "wsm/wsmfile/engine.hpp"
#include "wsm/local_origin.hpp"
#include "wsm/wsmfile/cli.hpp"
#include "wsm/devices/device_settings.hpp"
#include "wsm/bus/meminfo.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

using namespace wsm::wsmfile;
namespace fs = std::filesystem;
namespace mj = wsm::runtime::mj;

static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
#define CHECK_MSG(c, m) do { ++checks; if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c " -- " << m << "\n"; ++failures; } } while (0)

static std::string read(const fs::path& p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }
static Loader disk_loader() {
    return [](const std::string& p, std::string& out, std::string& err) {
        std::ifstream f(p, std::ios::binary);
        if (!f) { err = "not found"; return false; }
        std::stringstream s; s << f.rdbuf(); out = s.str(); return true;
    };
}
static std::string all_diags(const Loaded& L) { std::string o; for (auto& d : L.diags) o += "    " + format_diag(L, d) + "\n"; return o; }
static bool has_diag(const Loaded& L, Diag::Sev sev, int line, int col, const std::string& text) {
    for (auto& d : L.diags)
        if (d.sev == sev && d.pos.line == line && d.pos.col == col && (d.path + ": " + d.message).find(text) != std::string::npos) return true;
    return false;
}

// ---------------------------------------------------------------- TOML reader

static toml::Value parse_ok(const std::string& t) {
    toml::Value v; toml::ParseError e;
    const bool ok = toml::parse(t, v, e);
    CHECK_MSG(ok, e.pos.line << ":" << e.pos.col << " " << e.message << " in: " << t);
    return v;
}
static toml::ParseError parse_bad(const std::string& t) {
    toml::Value v; toml::ParseError e;
    CHECK_MSG(!toml::parse(t, v, e), "accepted: " << t);
    return e;
}

static void toml_tests() {
    auto v = parse_ok("a = \"x\\ty\\u00e9\\U0001F600\"\nb = 'C:\\path'\nc = 0x10\nd = -17\ne = +3.5e2\nf = inf\ng = true\nh = [1, [2, 3], \"x\",]\n");
    CHECK(v.get("a")->s == "x\ty\xC3\xA9\xF0\x9F\x98\x80");
    CHECK(v.get("b")->s == "C:\\path");
    CHECK(v.get("c")->i == 16 && v.get("d")->i == -17 && v.get("e")->f == 350.0);
    CHECK(v.get("f")->is_float() && v.get("g")->b && v.get("h")->a.size() == 3 && v.get("h")->a[1].a.size() == 2);
    v = parse_ok("s = \"\"\"\nline1\n  line2 \\\n    joined\"\"\"\nl = '''\nraw \\n '''\nq = \"\"\"a\"\"\"\"\n");
    CHECK(v.get("s")->s == "line1\n  line2 joined");
    CHECK(v.get("l")->s == "raw \\n ");
    CHECK(v.get("q")->s == "a\"");
    v = parse_ok("[a.b]\nx = 1\n[a]\ny = 2\n[[t]]\nn = 1\n[[t]]\nn = 2\n[t.sub]\nk = 3\n");
    CHECK(v.get("a")->get("b")->get("x")->i == 1 && v.get("a")->get("y")->i == 2);
    CHECK(v.get("t")->a.size() == 2 && v.get("t")->a[1].get("sub")->get("k")->i == 3);
    v = parse_ok("\"quoted key\" = 1\n'lit.key' = 2\na.\"b c\".d = 3\nin = { x = 1, y.z = 2 }\n");
    CHECK(v.get("quoted key")->i == 1 && v.get("lit.key")->i == 2 && v.get("a")->get("b c")->get("d")->i == 3);
    CHECK(v.get("in")->get("y")->get("z")->i == 2);
    v = parse_ok("\xEF\xBB\xBF" "a = 1\r\n# comment\r\n");
    CHECK(v.get("a")->i == 1);
    v = parse_ok("arr = [\n  1, # one\n  2,\n]\n");
    CHECK(v.get("arr")->a.size() == 2);
    // positions
    v = parse_ok("\n\n  key = \"value\"\n");
    CHECK(v.get("key")->pos.line == 3 && v.get("key")->pos.col == 9 && v.get("key")->key_pos.col == 3);
    { toml::Value x; toml::ParseError pe; CHECK(!toml::parse("a = \"" "\xC3\xA9" "\" x\n", x, pe) && pe.pos.col == 9); }   // columns count characters
    // errors
    auto e = parse_bad("a = 1\na = 2\n"); CHECK(e.pos.line == 2 && e.message.find("defined twice") != std::string::npos);
    e = parse_bad("x = {a = 1}\n[x]\n"); CHECK(e.pos.line == 2);
    e = parse_bad("x = {a = 1}\n[x.b]\n"); CHECK(e.message.find("inline table") != std::string::npos);
    e = parse_bad("x = { a = 1,\n b = 2 }\n"); CHECK(e.message.find("one line") != std::string::npos);
    e = parse_bad("a = 1979-05-27\n"); CHECK(e.message.find("dates") != std::string::npos);
    e = parse_bad("a = -0x10\n"); CHECK(e.message.find("sign") != std::string::npos);
    e = parse_bad("a = 0x\n"); CHECK(e.message.find("not a valid number") != std::string::npos);
    e = parse_bad("a = 1__0\n"); CHECK(e.message.find("not a valid number") != std::string::npos);
    e = parse_bad("a = 99999999999999999999\n"); CHECK(e.message.find("too large") != std::string::npos);
    e = parse_bad("a = \"\\x41\"\n"); CHECK(e.message.find("unknown escape") != std::string::npos && e.pos.col == 6);
    e = parse_bad("a = \"\\uD800\"\n"); CHECK(e.message.find("Unicode") != std::string::npos);
    e = parse_bad("a = \"\"\"never\n"); CHECK(e.message.find("never closed") != std::string::npos);
    e = parse_bad("[a\n"); CHECK(e.message.find("']'") != std::string::npos);
    e = parse_bad("[[a]\n"); CHECK(e.message.find("']]'") != std::string::npos);
    e = parse_bad("= 1\n"); CHECK(e.message.find("key is missing") != std::string::npos);
    e = parse_bad("a b = 1\n"); CHECK(e.message.find("expected '='") != std::string::npos);
    e = parse_bad("a = 1\r b = 2\n"); CHECK(e.message.find("carriage return") != std::string::npos);
    e = parse_bad("a.b = 1\na = 2\n"); CHECK(e.message.find("defined twice") != std::string::npos);
    e = parse_bad("a = [1, 2\n"); CHECK(e.message.find("never closed") != std::string::npos);
    e = parse_bad("a = trueish\n"); CHECK(e.message.find("strings need quotes") != std::string::npos);
    e = parse_bad("a = \"tab\x01\"\n"); CHECK(e.message.find("control") != std::string::npos);
    std::string deep = "a = "; for (int i = 0; i < 40; ++i) deep += "["; for (int i = 0; i < 40; ++i) deep += "]";
    e = parse_bad(deep + "\n"); CHECK(e.message.find("too deeply") != std::string::npos);
    e = parse_bad(std::string((1u << 20) + 10, '#')); CHECK(e.message.find("1 MiB") != std::string::npos);
    // writing
    CHECK(toml::quote("C:\\x") == "'C:\\x'" && toml::quote("a\"b") == "\"a\\\"b\"" && toml::quote("it's \\") == "\"it's \\\\\"");
    CHECK(toml::key("show-hide") == "show-hide" && toml::key("a b") == "\"a b\"");
}

// ---------------------------------------------------------------- fixtures

static void fixture_tests(const fs::path& dir) {
    int files = 0;
    for (const char* kind : {"valid", "invalid"}) {
        for (auto& ent : fs::directory_iterator(dir / kind)) {
            if (ent.path().extension() != ".toml") continue;
            ++files;
            const std::string text = read(ent.path());
            const Loaded L = load_text(text, ent.path().filename().string(), {});
            const bool want_ok = std::string(kind) == "valid";
            CHECK_MSG(L.ok() == want_ok, ent.path().filename().string() << (want_ok ? " has errors:\n" : " has no errors\n") << all_diags(L));
            std::istringstream in(text);
            std::string line;
            int expects = 0;
            while (std::getline(in, line)) {
                for (auto [tag, sev] : {std::pair{"# expect-error: ", Diag::Sev::Error}, std::pair{"# expect-warning: ", Diag::Sev::Warning}}) {
                    if (line.rfind(tag, 0) != 0) continue;
                    ++expects;
                    std::string rest = line.substr(std::string(tag).size());
                    if (!rest.empty() && rest.back() == '\r') rest.pop_back();
                    int l = 0, c = 0; char colon = 0;
                    std::istringstream rs(rest);
                    rs >> l >> colon >> c;
                    std::string want; std::getline(rs, want);
                    if (!want.empty() && want[0] == ' ') want.erase(0, 1);
                    CHECK_MSG(has_diag(L, sev, l, c, want), ent.path().filename().string() << ": missing " << rest << "\n  got:\n" << all_diags(L));
                }
            }
            if (!want_ok) CHECK_MSG(expects > 0, ent.path().filename().string() << " lists no expected error");
        }
    }
    CHECK(files >= 50);
    std::cout << "  " << files << " fixtures\n";
}

static void layering_tests(const fs::path& dir) {
    const fs::path d = dir / "layered";
    auto getenv_fn = [&](const std::string& n) { return n == "WSM_TEST_DIR" ? d.string() : std::string(); };
    {
        const Loaded L = load((d / "user.toml").string(), disk_loader(), getenv_fn);
        CHECK_MSG(L.ok(), all_diags(L));
        CHECK(L.config.vm.auto_start == true);          // from the machine file
        CHECK(L.config.vm.idle_shutdown == false);      // user file wins
        CHECK(L.config.links.rules && L.config.links.rules->size() == 1 && (*L.config.links.rules)[0].match == "github.com");   // arrays replace
        CHECK(L.config.network.mode == std::string("nat"));
        CHECK(L.files.size() == 2);
    }
    {
        const Loaded L = load((d / "loop-a.toml").string(), disk_loader(), getenv_fn);
        CHECK(!L.ok());
        bool found = false; for (auto& x : L.diags) found |= x.message.find("includes itself") != std::string::npos;
        CHECK_MSG(found, all_diags(L));
    }
    {
        const Loaded L = load((d / "optional-missing.toml").string(), disk_loader(), getenv_fn);
        CHECK_MSG(L.ok(), all_diags(L));
        bool warned = false; for (auto& x : L.diags) warned |= x.sev == Diag::Sev::Warning && x.message.find("skipped") != std::string::npos;
        CHECK(warned);
    }
    {
        const Loaded L = load((d / "bad-include.toml").string(), disk_loader(), getenv_fn);
        CHECK(!L.ok());
        bool in_broken = false;
        for (auto& x : L.diags) in_broken |= x.pos.src == 1 && x.pos.line == 3 && L.files[1].path.find("broken.toml") != std::string::npos;
        CHECK_MSG(in_broken, all_diags(L));
    }
    {   // %VAR% that is not set
        const Loaded L = load_text("schema_version = 1\n[include]\nfiles = [\"%NOPE%/x.toml\"]\n", "/tmp/w.toml", disk_loader(), getenv_fn);
        CHECK(!L.ok() && has_diag(L, Diag::Sev::Error, 3, 10, "%NOPE% is not set"));
    }
}

// ---------------------------------------------------------------- a fake wsmd

struct FakeWsmd {
    int cpus = 4, mib = 5120; std::string gpu = "";
    bool auto_start = false, idle = false, audio = false, iconic = false, native = false, shortcut = false, share = true, files_running = false;
    std::string ui_scale = "auto", host_usage = "balanced";
    std::string second = "{\"mode\":\"off\",\"count\":1,\"main_monitor\":-1,\"displays\":[{\"monitor\":-1,\"width\":0,\"height\":0},{\"monitor\":-1,\"width\":0,\"height\":0}]}";
    std::string canvas = "{\"mode\":\"off\",\"source\":\"auto\",\"gap\":48}";
    bool rp_enabled = false; Size lean{3, 6144}, desk{5, 10240};
    std::string links = "{\"rules\":[],\"default\":\"windows\",\"mac_to_windows\":false,\"ask_first\":[]}";
    std::string notify = "{\"enabled\":false,\"respect_focus_assist\":true,\"show_body\":true,\"rate_per_minute\":20,\"rate_per_app_per_minute\":6,\"apps\":[]}";
    std::map<std::string, std::string> hotkeys{{"show-hide", "Ctrl+Alt+H"}, {"launcher", "Ctrl+Alt+Space"}, {"pause-resume", "Ctrl+Alt+P"}, {"desktop", "Ctrl+Alt+M"}};
    std::string net_mode = "nat", adapter = "";
    std::vector<Forward> forwards;
    std::string integration = "{\"start_menu_folder\":\"Mac Apps\",\"desktop_shortcuts\":true,\"context_menu\":true,\"open_with\":[\".dmg\",\".pkg\",\".app\"]}";
    std::string snaps = "{\"max_auto\":3,\"reserve_gb\":0,\"auto_update\":true,\"auto_repair\":true,\"safety_before_restore\":true}";
    std::string lib_settings = "{\"update_policy\":\"ask\",\"update_check\":\"daily\",\"update_time\":\"\",\"start_vm\":false}";
    struct App { std::string id, name, source, policy, pin; };
    std::vector<App> apps{{"com.apple.Safari", "Safari", "builtin:/Applications/Safari.app", "", ""}};
    wsm::devices::DeviceSettings devices;                    // /api/settings/devices, parsed by wsmd's own code
    std::map<std::string, std::string> usb_remember;        // device -> mac|windows
    wsm::bus::mem::Settings memory;                          // /api/settings/memory, merged by wsmd's own code
    std::string state = "ready";
    std::set<std::string> guest_done;   // op lines in place
    std::vector<std::string> log;       // POSTs received
    std::string fail_path;              // a POST to this path answers 500
    bool missing_integration = false;   // an older wsmd without /api/settings/integration
    int job = 0; std::string job_result; int polls = 0;

    static std::string merge(const std::string& base, const std::string& patch) {
        mj::Value b, p; mj::parse(base, b); mj::parse(patch, p);
        for (auto& kv : p.o) { bool set = false; for (auto& x : b.o) if (x.first == kv.first) { x.second = kv.second; set = true; } if (!set) b.o.push_back(kv); }
        return dump(b);
    }
    static std::string dump(const mj::Value& v) {
        switch (v.t) {
            case mj::Value::T::Null: return "null";
            case mj::Value::T::Bool: return v.b ? "true" : "false";
            case mj::Value::T::Num: { std::ostringstream o; o << v.n; return o.str(); }
            case mj::Value::T::Str: return mj::quote(v.s);
            case mj::Value::T::Arr: { std::string o = "["; for (size_t i = 0; i < v.a.size(); ++i) o += (i ? "," : "") + dump(v.a[i]); return o + "]"; }
            case mj::Value::T::Obj: { std::string o = "{"; for (size_t i = 0; i < v.o.size(); ++i) o += (i ? "," : "") + mj::quote(v.o[i].first) + ":" + dump(v.o[i].second); return o + "}"; }
        }
        return "";
    }
    static std::string b(bool x) { return x ? "true" : "false"; }

    int operator()(const std::string& m, const std::string& path, const std::string& body, std::string& out) {
        if (m == "POST") log.push_back(path + " " + body);
        if (m == "POST" && path == fail_path) { out = "{\"ok\":false,\"error\":\"simulated failure\"}"; return 500; }
        auto onoff = [&](bool& flag) { if (body != "on" && body != "off") { out = "{\"ok\":false}"; return 400; } flag = body == "on"; out = "{\"ok\":true}"; return 200; };
        if (m == "GET") {
            if (path == "/api/vm/status") out = "{\"state\":\"" + state + "\"}";
            else if (path == "/api/settings/resources") out = "{\"cpus\":" + std::to_string(cpus) + ",\"memory_mib\":" + std::to_string(mib) + "}";
            else if (path == "/api/settings/gpu") out = "{\"selected\":" + mj::quote(gpu) + "}";
            else if (path == "/api/settings/auto-start") out = "{\"enabled\":" + b(auto_start) + "}";
            else if (path == "/api/settings/idle-shutdown") out = "{\"enabled\":" + b(idle) + "}";
            else if (path == "/api/settings/audio-input") out = "{\"enabled\":" + b(audio) + "}";
            else if (path == "/api/settings/ui-scale") out = "{\"setting\":" + mj::quote(ui_scale) + "}";
            else if (path == "/api/settings/second-display") out = "{\"ok\":true,\"settings\":" + second + ",\"restart_needed\":false,\"state\":null}";
            else if (path == "/api/settings/canvas-display") out = "{\"ok\":true,\"settings\":" + canvas + ",\"restart_needed\":false,\"state\":null}";
            else if (path == "/api/settings/host-usage") out = "{\"mode\":" + mj::quote(host_usage) + "}";
            else if (path == "/api/settings/resource-profiles") out = "{\"enabled\":" + b(rp_enabled) + ",\"profiles\":{\"lean\":" + detail::size_json(lean) + ",\"desktop\":" + detail::size_json(desk) + "}}";
            else if (path == "/api/library") {
                std::string a = "[";
                for (size_t i = 0; i < apps.size(); ++i) a += std::string(i ? "," : "") + "{\"id\":" + mj::quote(apps[i].id) + ",\"name\":" + mj::quote(apps[i].name) + ",\"source\":" + mj::quote(apps[i].source) + ",\"policy\":" + mj::quote(apps[i].policy) + ",\"pin\":" + mj::quote(apps[i].pin) + "}";
                out = "{\"settings\":" + lib_settings + ",\"apps\":" + a + "]}";
            }
            else if (path == "/api/settings/links") out = links;
            else if (path == "/api/settings/notifications") out = notify;
            else if (path == "/api/settings/hotkeys") {
                out = "{\"hotkeys\":["; bool f = true;
                for (auto& kv : hotkeys) { out += std::string(f ? "" : ",") + "{\"action\":" + mj::quote(kv.first) + ",\"chord\":" + mj::quote(kv.second) + "}"; f = false; }
                out += "]}";
            }
            else if (path == "/api/share") out = "{\"enabled\":" + b(share) + "}";
            else if (path == "/api/files/status") out = "{\"running\":" + b(files_running) + "}";
            else if (path == "/api/net/status") {
                out = "{\"mode\":" + mj::quote(net_mode) + ",\"adapter\":" + mj::quote(adapter) + ",\"adapters\":[{\"id\":\"{GUID-1}\",\"name\":\"Ethernet\"}],\"forwards\":[";
                for (size_t i = 0; i < forwards.size(); ++i) out += std::string(i ? "," : "") + detail::forward_json(forwards[i]);
                out += "]}";
            }
            else if (path == "/api/settings/integration") { if (missing_integration) { out = "Not Found"; return 404; } out = integration; }
            else if (path == "/api/settings/iconic-thumbnails") out = "{\"enabled\":" + b(iconic) + "}";
            else if (path == "/api/settings/native-resample") out = "{\"enabled\":" + b(native) + "}";
            else if (path == "/api/session") out = "{\"shortcut\":" + b(shortcut) + "}";
            else if (path == "/api/snapshots") out = "{\"settings\":" + snaps + ",\"points\":[]}";
            else if (path == "/api/settings/memory") {
                const std::string js = wsm::bus::mem::settings_json(memory);
                out = "{\"ok\":true," + js.substr(1, js.size() - 2) + ",\"state\":{\"bus_open\":false}}";
            }
            else if (path == "/api/settings/devices") {
                std::string r = "[";
                for (auto& kv : usb_remember) r += std::string(r.size() > 1 ? "," : "") + "{\"device\":" + mj::quote(kv.first) + ",\"choice\":" + mj::quote(kv.second) + "}";
                const std::string js = wsm::devices::to_json(devices);
                out = "{\"ok\":true," + js.substr(1, js.size() - 2) + ",\"usb_remember\":" + r + "],\"status\":{\"bus_open\":false}}";
            }
            else if (path.rfind("/api/library/job", 0) == 0 || path.rfind("/api/guest/config/job", 0) == 0) {
                if (++polls < 3) { out = "{\"done\":false}"; return 200; }
                out = job_result; return 200;
            }
            else { out = "Not Found"; return 404; }
            return 200;
        }
        mj::Value v; mj::parse(body, v);
        if (path == "/api/settings/resources") {
            if (rp_enabled) { out = "{\"ok\":false,\"error\":\"Resource profiles are on.\"}"; return 409; }
            std::istringstream in(body); in >> cpus >> mib; out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/settings/gpu") { gpu = body == "auto" ? "" : body; out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/auto-start") return onoff(auto_start);
        if (path == "/api/settings/idle-shutdown") return onoff(idle);
        if (path == "/api/settings/audio-input") return onoff(audio);
        if (path == "/api/settings/iconic-thumbnails") return onoff(iconic);
        if (path == "/api/settings/native-resample") return onoff(native);
        if (path == "/api/share") return onoff(share);
        if (path == "/api/settings/ui-scale") { ui_scale = body; out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/second-display") { second = merge(second, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/canvas-display") { canvas = merge(canvas, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/host-usage") { host_usage = body; out = "{\"mode\":\"" + body + "\"}"; return 200; }
        if (path == "/api/settings/resource-profiles") {
            rp_enabled = v.boolean("enabled", rp_enabled);
            if (auto* l = v.get("lean")) lean = {static_cast<int>(l->num("cpus", 0)), static_cast<int>(l->num("memory_mib", 0))};
            if (auto* d = v.get("desktop")) desk = {static_cast<int>(d->num("cpus", 0)), static_cast<int>(d->num("memory_mib", 0))};
            out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/settings/links") { links = merge(links, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/notifications") { notify = merge(notify, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/settings/integration") { integration = merge(integration, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/library/settings") { lib_settings = merge(lib_settings, body); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/snapshots") {
            mj::Value p = v; p.o.erase(p.o.begin());   // drop "action"
            snaps = merge(snaps, dump(p)); out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/settings/memory") {
            const std::string problem = wsm::bus::mem::merge_settings(memory, body);
            if (!problem.empty()) { out = "{\"ok\":false,\"error\":" + mj::quote(problem) + "}"; return 400; }
            out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/settings/devices") {   // like wsmd: usb_remember replaces the list, the rest merges
            const std::string problem = wsm::devices::merge_json(devices, body);
            if (!problem.empty()) { out = "{\"ok\":false,\"error\":" + mj::quote(problem) + "}"; return 400; }
            if (const mj::Value* ur = v.get("usb_remember")) {
                usb_remember.clear();
                for (auto& e : ur->a) if (e.str("choice") != "ask") usb_remember[e.str("device")] = e.str("choice");
            }
            out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/settings/hotkeys") {
            const std::string a = v.str("action"), c = v.str("chord");
            for (auto& kv : hotkeys) if (kv.first != a && !c.empty() && kv.second == c) { out = "{\"ok\":false,\"error\":\"" + c + " is already used\"}"; return 409; }
            hotkeys[a] = c; out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/files/start") { if (state != "ready") { out = "{\"ok\":false,\"error\":\"macOS isn't running\"}"; return 409; } files_running = true; out = "{\"running\":true}"; return 200; }
        if (path == "/api/files/stop") { files_running = false; out = "{\"running\":false}"; return 200; }
        if (path == "/api/session/shortcut") { shortcut = body.find("false") == std::string::npos; out = "{\"ok\":true}"; return 200; }
        if (path == "/api/net/mode") { net_mode = v.str("mode"); adapter = v.str("adapter") == "Ethernet" ? "{GUID-1}" : v.str("adapter"); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/net/forward") {
            Forward f; f.host = static_cast<int>(v.num("host", 0)); f.guest = static_cast<int>(v.num("guest", 0)); f.proto = v.str("proto", "tcp"); f.bind = v.str("bind", "127.0.0.1"); f.label = v.str("label");
            for (auto& o : forwards) if (o.same_port(f)) { out = "{\"ok\":false,\"error\":\"PC port in use\"}"; return 400; }
            forwards.push_back(f); out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/net/forward/remove") {
            const int h = static_cast<int>(v.num("host", 0)); const std::string pr = v.str("proto", "tcp");
            const size_t before = forwards.size();
            std::erase_if(forwards, [&](const Forward& f) { return f.host == h && f.proto == pr; });
            if (forwards.size() == before) { out = "{\"ok\":false,\"error\":\"No such forward.\"}"; return 400; }
            out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/library/install") {
            apps.push_back({v.str("id"), v.str("id"), v.str("source"), v.str("policy"), v.str("pin")});
            polls = 0; job_result = "{\"done\":true,\"ok\":true}"; out = "{\"ok\":true,\"job\":" + std::to_string(++job) + "}"; return 200;
        }
        if (path == "/api/library/policy") {
            for (auto& a : apps) if (a.id == v.str("id")) { a.policy = v.str("policy"); a.pin = v.str("pin"); }
            out = "{\"ok\":true}"; return 200;
        }
        if (path == "/api/apps/remove") { std::erase_if(apps, [&](const App& a) { return a.id == body; }); out = "{\"ok\":true}"; return 200; }
        if (path == "/api/guest/config") {
            const bool check = v.str("mode") == "check";
            std::string res = "{\"done\":true,\"ok\":true,\"results\":[";
            size_t i = 0;
            for (auto& op : v.get("ops")->a) {
                const bool in_place = guest_done.count(op.s) > 0;
                if (!check) guest_done.insert(op.s);
                res += std::string(i++ ? "," : "") + "{\"state\":\"" + (in_place ? "ok" : check ? "need" : "done") + "\"}";
            }
            polls = 0; job_result = res + "]}"; out = "{\"ok\":true,\"job\":" + std::to_string(++job) + "}"; return 202;
        }
        out = "{\"ok\":false,\"error\":\"unknown endpoint\"}"; return 404;
    }
};

static Env make_env(FakeWsmd& d, std::map<std::string, std::string>& files) {
    Env env;
    env.http = [&d](const std::string& m, const std::string& p, const std::string& b, std::string& o) { return d(m, p, b, o); };
    env.read_file = [&files](const std::string& p, std::string& out, std::string& err) {
        auto it = files.find(p); if (it == files.end()) { err = "not found"; return false; } out = it->second; return true;
    };
    env.write_file = [&files](const std::string& p, const std::string& t) { files[p] = t; return true; };
    env.config_path = "C:/WSM/runtime/config/wsm.toml";
    env.journal_path = "C:/WSM/runtime/config/wsmfile-journal.json";
    int64_t now = 1000;
    env.now_ms = [now]() mutable { return now += 10; };
    return env;
}

static Plan plan_for(const std::string& text, Env& env, Loaded* out = nullptr) {
    Loaded L = load_text(text, env.config_path, env.read_file);
    CHECK_MSG(L.ok(), all_diags(L));
    const Live live = gather(L.config, env);
    if (out) *out = L;
    return diff(L.config, live);
}

static void engine_tests(const fs::path& dir) {
    // 1. The full fixture: apply, then a second diff is empty (idempotent), export validates, rollback restores.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        const std::string text = read(dir / "valid" / "full.toml");
        Plan p = plan_for(text, env);
        CHECK(!p.empty() && p.restart_needed());
        ApplyResult r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(d.cpus == 6 && d.mib == 12288 && d.gpu == "10de:2684" && d.auto_start && d.audio && d.ui_scale == "150" && d.host_usage == "low");
        CHECK(d.hotkeys["launcher"] == "" && d.hotkeys["pause-resume"] == "Ctrl+Alt+P");
        CHECK(d.net_mode == "bridged" && d.adapter == "{GUID-1}" && d.forwards.size() == 2);
        CHECK(d.iconic && d.shortcut && d.files_running);
        CHECK(d.canvas.find("\"mode\":\"auto\"") != std::string::npos && d.canvas.find("\"source\":\"screendump\"") != std::string::npos);
        CHECK(d.second.find("\"mode\":\"auto\"") != std::string::npos && d.second.find("\"count\":2") != std::string::npos &&
              d.second.find("\"monitor\":2,\"width\":1920,\"height\":1080") != std::string::npos && d.second.find("\"main_monitor\":0") != std::string::npos);
        CHECK(d.links.find("github.com") != std::string::npos && d.notify.find("\"show_body\":false") != std::string::npos);
        CHECK(d.snaps.find("\"max_auto\":5") != std::string::npos && d.integration.find("\"desktop_shortcuts\":false") != std::string::npos);
        CHECK(d.apps.size() == 4);   // Safari was there; firefox, slack, coteditor installed
        CHECK(d.devices.wifi_status && d.devices.audio.enabled && d.devices.audio.output == "Speakers (Realtek(R) Audio)" && d.devices.audio.input == "off");
        CHECK(d.devices.camera.mode == "uvc" && d.devices.camera.device == "Integrated Camera" && d.devices.camera.transfer == "iso");
        CHECK(d.devices.input.enabled && d.devices.input.rules.size() == 2 && d.devices.input.rules[1].match == "045e:028e");
        CHECK(d.usb_remember.size() == 2 && d.usb_remember["0a12:0001@1-4"] == "mac" && d.usb_remember["046d:c52b/ABC123"] == "windows");
        CHECK(d.guest_done.size() == 10);
        CHECK(files.count(env.journal_path) && files[env.journal_path].find("\"state\":\"applied\"") != std::string::npos);
        Plan again = plan_for(text, env);
        CHECK_MSG(again.empty(), plan_text(again));
        // export -> validate -> no diff against the same WSM
        const std::string exported = to_toml(gather(Config{}, env));
        Loaded E = load_text(exported, "exported.toml", {});
        CHECK_MSG(E.ok(), all_diags(E) << exported);
        const Plan ep = diff(E.config, gather(E.config, env));
        CHECK_MSG(ep.empty(), plan_text(ep) << exported);
        // rollback undoes the reversible steps
        std::string err;
        ApplyResult rb = rollback(env, err);
        CHECK(d.cpus == 4 && d.mib == 5120 && d.gpu == "" && !d.auto_start && d.ui_scale == "auto" && d.host_usage == "balanced");
        CHECK(d.forwards.empty() && d.net_mode == "nat" && !d.iconic);
        CHECK(d.hotkeys["launcher"] == "Ctrl+Alt+Space");
        CHECK(!d.devices.wifi_status && !d.devices.audio.enabled && d.devices.audio.output == "default" && d.devices.camera.mode == "off");
        CHECK(!d.devices.input.enabled && d.devices.input.rules.empty() && d.usb_remember.empty());
        CHECK(!rb.rolled_back);    // guest steps can't be undone: reported, not hidden
        CHECK(files[env.journal_path].find("\"undone\"") != std::string::npos);
        ApplyResult rb2 = rollback(env, err);
        (void)rb2;
    }
    // 1a. [memory]: on by default (nothing to do); release needs a restart, adaptive and the limit do not.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[memory]\nadaptive = true\nrelease = \"auto\"\nlimit_mib = 0\n", env);
        CHECK_MSG(p.empty(), plan_text(p));
        p = plan_for("schema_version = 1\n[memory]\nlimit_mib = 8192\n", env);
        CHECK(p.steps.size() == 1 && !p.restart_needed() && p.steps[0].call.body == "{\"limit_mib\":8192}");
        CHECK(p.steps[0].undo.body == "{\"limit_mib\":0}");
        p = plan_for("schema_version = 1\n[memory]\nadaptive = false\nrelease = \"off\"\n", env);
        CHECK(p.steps.size() == 1 && p.restart_needed());
        ApplyResult r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(!d.memory.adaptive && d.memory.release == "off");
        CHECK_MSG(plan_for("schema_version = 1\n[memory]\nadaptive = false\nrelease = \"off\"\n", env).empty(), "memory is idempotent");
        // WSM turned release off by itself: the file's "auto" turns it on again and clears the reason
        d.memory.release = "off"; d.memory.adaptive = true; d.memory.off_reason = "the WSM bus did not open in 5 minutes";
        p = plan_for("schema_version = 1\n[memory]\nrelease = \"auto\"\n", env);
        CHECK(p.steps.size() == 1);
        r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(d.memory.release == "auto" && d.memory.off_reason.empty());
        Loaded bad = load_text("schema_version = 1\n[memory]\nlimit_mib = 1024\nrelease = \"discard\"\n", "m.toml", {});
        int errs = 0; for (auto& x : bad.diags) errs += x.sev == Diag::Sev::Error;
        CHECK_MSG(errs == 2, "limit below 2 GB and a private-RAM mode are refused");
        // export writes the section
        const std::string out = to_toml(gather(Config{}, env));
        CHECK_MSG(out.find("[memory]\nadaptive = true\nlimit_mib = 0\nrelease = \"auto\"") != std::string::npos, out);
    }
    // 1b. [devices]: QEMU-level fields need a restart, input and USB choices do not; "ask" means "not remembered".
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[devices.usb]\nremember = [ { device = \"0a12:0001\", choice = \"ask\" } ]\n", env);
        CHECK_MSG(p.empty(), plan_text(p));
        p = plan_for("schema_version = 1\n[devices.input]\nenabled = true\n[devices.usb]\nremember = [ { device = \"0A12:0001\", choice = \"mac\" } ]\n", env);
        CHECK(p.steps.size() == 2 && !p.restart_needed());
        ApplyResult r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(d.devices.input.enabled && d.usb_remember["0a12:0001"] == "mac");
        CHECK_MSG(plan_for("schema_version = 1\n[devices.usb]\nremember = [ { device = \"0a12:0001\", choice = \"mac\" } ]\n", env).empty(), "remember is idempotent");
        p = plan_for("schema_version = 1\n[devices.camera]\nmode = \"uvc\"\ntransfer = \"bulk\"\n", env);
        CHECK(p.steps.size() == 1 && p.restart_needed() && p.steps[0].call.body == "{\"camera\":{\"mode\":\"uvc\",\"transfer\":\"bulk\"}}");
        CHECK(p.steps[0].undo.body == "{\"camera\":{\"mode\":\"off\",\"transfer\":\"iso\"}}");
        // An older wsmd without the endpoint: the step is still planned, with a note and no undo.
        Loaded L = load_text("schema_version = 1\n[devices]\nwifi_status = true\n", env.config_path, env.read_file);
        Live live = gather(L.config, env);
        live.unreadable.push_back("GET /api/settings/devices");
        live.c.devices = {};
        Plan old = diff(L.config, live);
        CHECK(old.steps.size() == 1 && old.steps[0].undo.empty() && !old.notes.empty());
        // Two microphones: a warning, not an error.
        Loaded W = load_text("schema_version = 1\n[vm]\naudio_input = true\n[devices.audio]\nenabled = true\n", "w.toml", {});
        bool warned = false; for (auto& x : W.diags) warned |= x.sev == Diag::Sev::Warning && x.message.find("two microphones") != std::string::npos;
        CHECK(W.ok() && warned);
    }
    // 2. A failure rolls back what was done before it, and skips the rest.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        d.fail_path = "/api/settings/ui-scale";
        Plan p = plan_for("schema_version = 1\n[vm]\ncpus = 6\nmemory_mib = 8192\nauto_start = true\n[vm.display]\nui_scale = 125\n[shell]\niconic_thumbnails = true\n", env);
        ApplyResult r = apply(p, env);
        CHECK(!r.ok && r.rolled_back && r.error.find("simulated failure") != std::string::npos);
        CHECK(d.cpus == 4 && d.mib == 5120 && !d.auto_start && !d.iconic);
        bool skipped = false; for (auto& s : r.steps) skipped |= s.status == "skipped";
        CHECK(skipped);
        CHECK(files[env.journal_path].find("\"state\":\"rolled_back\"") != std::string::npos);
        std::string err;
        ApplyResult again = rollback(env, err);
        CHECK(!again.ok && err.find("already rolled back") != std::string::npos);
    }
    // 3. Dry run changes nothing.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[vm]\nauto_start = true\n", env);
        ApplyResult r = apply(p, env, true, true);
        CHECK(r.ok && r.dry_run && !d.auto_start && r.steps.size() == 1 && r.steps[0].status == "would_apply" && d.log.empty());
    }
    // 4. Hotkey swap: frees the chord first, so wsmd never sees a conflict.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[hotkeys]\nshow-hide = \"Ctrl+Alt+P\"\npause-resume = \"Ctrl+Alt+H\"\n", env);
        ApplyResult r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(d.hotkeys["show-hide"] == "Ctrl+Alt+P" && d.hotkeys["pause-resume"] == "Ctrl+Alt+H");
    }
    // 5. Profiles: turning them off comes before the fixed size (wsmd refuses a size while they are on).
    {
        FakeWsmd d; d.rp_enabled = true; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[vm]\ncpus = 6\nmemory_mib = 8192\n[resources.profiles]\nenabled = false\n", env);
        ApplyResult r = apply(p, env);
        CHECK_MSG(r.ok, r.error);
        CHECK(!d.rp_enabled && d.cpus == 6);
    }
    // 6. Forwards: a changed Mac port replaces the forward; prune removes extras only when asked.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Forward a; a.host = 8080; a.guest = 80; Forward b; b.host = 2222; b.guest = 22;
        d.forwards = {a, b};
        Plan p = plan_for("schema_version = 1\n[[network.forward]]\nhost = 8080\nguest = 8000\n", env);
        CHECK(apply(p, env).ok);
        CHECK(d.forwards.size() == 2 && d.forwards[1].guest == 8000);
        p = plan_for("schema_version = 1\n[network]\nprune_forwards = true\n[[network.forward]]\nhost = 8080\nguest = 8000\n", env);
        CHECK(apply(p, env).ok && d.forwards.size() == 1 && d.forwards[0].host == 8080);
    }
    // 7. Mac off: files.mac_files and [guest] are deferred, not failed; guest.start_vm asks wsmd to start it.
    {
        FakeWsmd d; d.state = "stopped"; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[files]\nmac_files = true\n[guest]\nbrew = [\"git\"]\n", env);
        CHECK(p.empty() && p.steps.size() == 2 && p.steps[0].deferred && p.steps[1].deferred);
        CHECK(apply(p, env).ok && d.log.empty());
        p = plan_for("schema_version = 1\n[guest]\nstart_vm = true\nbrew = [\"git\"]\n", env);
        CHECK(!p.empty() && p.steps[0].call.body.find("\"start_vm\":true") != std::string::npos);
    }
    // 8. Guest check: only the missing items are sent.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Config c; c.guest.brew = std::vector<std::string>{"git", "jq"};
        const auto ops = guest_ops(c.guest);
        d.guest_done.insert(ops[0].line); d.guest_done.insert(ops[1].line);   // Homebrew and git are there
        Plan p = plan_for("schema_version = 1\n[guest]\nbrew = [\"git\", \"jq\"]\n", env);
        CHECK(p.steps.size() == 1 && p.steps[0].summary == "guest: brew install jq");
        CHECK(apply(p, env).ok && d.guest_done.size() == 3);
        CHECK(plan_for("schema_version = 1\n[guest]\nbrew = [\"git\", \"jq\"]\n", env).empty());
    }
    // 9. Apps: policy change on an installed app; remove_unlisted never touches Apple's apps.
    {
        FakeWsmd d; d.apps.push_back({"org.mozilla.firefox", "Firefox", "cask:firefox", "ask", ""}); d.apps.push_back({"com.x.y", "Y", "url:https://e/y.dmg", "", ""});
        std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for("schema_version = 1\n[apps]\nremove_unlisted = true\n[[apps.install]]\nid = \"org.mozilla.firefox\"\nsource = \"cask:firefox\"\nupdate = \"auto\"\nversion = \"130.0\"\n", env);
        CHECK(apply(p, env).ok);
        CHECK(d.apps.size() == 2 && d.apps[0].id == "com.apple.Safari" && d.apps[1].policy == "auto" && d.apps[1].pin == "130.0");
    }
    // 10. An older wsmd without an endpoint: noted, still attempted (and its failure rolls back).
    {
        FakeWsmd d; d.missing_integration = true; std::map<std::string, std::string> files; Env env = make_env(d, files);
        d.fail_path = "/api/settings/integration";
        Plan p = plan_for("schema_version = 1\n[vm]\nauto_start = true\n[integration]\ncontext_menu = false\n", env);
        bool noted = false; for (auto& n : p.notes) noted |= n.find("/api/settings/integration") != std::string::npos;
        CHECK(noted);
        ApplyResult r = apply(p, env);
        CHECK(!r.ok && !d.auto_start);
    }
    // 11. The HTTP handler: validate errors with positions, diff, apply with save, current, export, journal.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        int code = 0; std::string json;
        CHECK(handle_config_api("POST", "/api/config/validate", "{\"text\":\"schema_version = 1\\n[vm]\\ncpus = 1\\n\"}", env, code, json));
        mj::Value v; CHECK(mj::parse(json, v) && !v.boolean("ok", true) && v.get("diagnostics")->a.size() >= 1);
        CHECK(v.get("diagnostics")->a[0].num("line", 0) == 3 && v.get("diagnostics")->a[0].str("path") == "vm.cpus");
        CHECK(handle_config_api("POST", "/api/config/diff", "schema_version = 1\n[vm]\nauto_start = true\n", env, code, json));
        CHECK(mj::parse(json, v) && v.boolean("ok", false) && v.get("plan")->num("changes", 0) == 1 && v.str("text").find("vm.auto_start") != std::string::npos);
        CHECK(handle_config_api("POST", "/api/config/apply", "{\"text\":\"schema_version = 1\\n[vm]\\nauto_start = true\\n\",\"save\":true}", env, code, json));
        CHECK(mj::parse(json, v) && v.boolean("ok", false) && d.auto_start && files[env.config_path].find("auto_start = true") != std::string::npos);
        CHECK(handle_config_api("GET", "/api/config/current", "", env, code, json) && json.find("auto_start = true") != std::string::npos);
        CHECK(handle_config_api("GET", "/api/config/export", "", env, code, json) && mj::parse(json, v) && v.str("text").find("auto_start = true") != std::string::npos);
        CHECK(handle_config_api("GET", "/api/config/journal", "", env, code, json) && code == 200);
        CHECK(handle_config_api("POST", "/api/config/rollback", "", env, code, json) && code == 200 && !d.auto_start);
        CHECK(!handle_config_api("GET", "/api/settings/links", "", env, code, json));
        CHECK(handle_config_api("GET", "/api/config/template", "", env, code, json) && mj::parse(json, v) && v.str("text") == init_template());
        // {} with no text: the saved file is used
        CHECK(handle_config_api("POST", "/api/config/diff", "{}", env, code, json) && mj::parse(json, v) && v.get("plan")->num("changes", 0) == 1);
    }
    // 12. The init template is valid and changes nothing.
    {
        FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
        Plan p = plan_for(init_template(), env);
        CHECK_MSG(p.empty(), plan_text(p));
    }
}


// ---------------------------------------------------------------- wsm config (the CLI) against the fake wsmd

static void cli_tests() {
    FakeWsmd d; std::map<std::string, std::string> files; Env env = make_env(d, files);
    cli::Io io;
    io.call = [&env](const std::string& m, const std::string& p, const std::string& b, std::string& o) {
        int code = 0;
        if (handle_config_api(m, p, b, env, code, o)) return code;
        o = "{\"error\":\"not_found\"}"; return 404;
    };
    io.read_file = env.read_file;
    io.write_file = env.write_file;
    io.exists = [&files](const std::string& p) { return files.count(p) > 0; };
    io.default_path = env.config_path;
    auto run = [&](std::vector<std::string> a, std::string& out, std::string& err) {
        std::ostringstream o, e; const int rc = cli::run(a, io, o, e); out = o.str(); err = e.str(); return rc;
    };
    std::string out, err;
    CHECK(run({"init"}, out, err) == 0 && files[env.config_path].find("schema_version = 1") != std::string::npos);
    CHECK(run({"init"}, out, err) == 1);                                    // never overwrites without --force
    CHECK(run({"validate"}, out, err) == 0 && out.find(": ok") != std::string::npos);
    CHECK(run({"apply"}, out, err) == 0 && out.find("Nothing to change") != std::string::npos);

    files["C:/me/bad.toml"] = "schema_version = 1\n[vm]\ncpu = 4\n";
    CHECK(run({"validate", "C:/me/bad.toml"}, out, err) == 1 && err.find("3:1") != std::string::npos && err.find("did you mean") != std::string::npos);
    CHECK(run({"apply", "C:/me/bad.toml"}, out, err) == 1 && err.find("not valid") != std::string::npos);

    files["C:/me/w.toml"] = "schema_version = 1\n[vm]\nauto_start = true\n[network]\n[[network.forward]]\nhost = 8080\nguest = 80\n";
    CHECK(run({"diff", "C:/me/w.toml"}, out, err) == 0 && out.find("auto_start") != std::string::npos && out.find("8080") != std::string::npos);
    CHECK(run({"apply", "C:/me/w.toml", "--dry-run"}, out, err) == 0 && out.find("Dry run") != std::string::npos && !d.auto_start);
    CHECK_MSG(run({"apply", "C:/me/w.toml"}, out, err) == 0 && d.auto_start, out << err);
    CHECK(out.find("ok") != std::string::npos);
    CHECK(run({"apply", "C:/me/w.toml"}, out, err) == 0 && out.find("Nothing to change") != std::string::npos);
    CHECK(run({"export"}, out, err) == 0 && out.find("auto_start = true") != std::string::npos && out.find("host = 8080") != std::string::npos);
    CHECK(run({"export", "C:/me/w.toml"}, out, err) == 1);                 // exists
    CHECK(run({"export", "C:/me/out.toml", "--force"}, out, err) == 0 && files["C:/me/out.toml"].find("auto_start = true") != std::string::npos);
    CHECK(run({"show", "C:/me/w.toml"}, out, err) == 0 && out.find("[[network.forward]]") != std::string::npos);
    CHECK(run({"rollback"}, out, err) == 0 && !d.auto_start);
    CHECK(run({"rollback"}, out, err) == 1);                                // already rolled back
    CHECK(run({"apply", "C:/me/missing.toml"}, out, err) == 1 && err.find("cannot read") != std::string::npos);
    CHECK(run({"frobnicate"}, out, err) == 2);
    CHECK(run({"apply", "--bogus"}, out, err) == 2);
    io.call = nullptr;
    CHECK(run({"diff", "C:/me/w.toml"}, out, err) == 1 && err.find("not running") != std::string::npos);
    CHECK(run({"validate", "C:/me/w.toml"}, out, err) == 0);               // offline is fine
}

// ---------------------------------------------------------------- schema and docs agree with the validator

static void collect_schema_keys(const mj::Value& node, const std::string& prefix, std::set<std::string>& out) {
    const mj::Value* props = node.get("properties");
    if (!props || !props->is_obj()) return;
    for (auto& kv : props->o) {
        const std::string path = prefix.empty() ? kv.first : prefix + "." + kv.first;
        const mj::Value& sub = kv.second;
        const std::string type = sub.str("type");
        if (type == "object" && sub.get("properties")) collect_schema_keys(sub, path, out);
        else if (type == "array" && sub.get("items") && sub.get("items")->str("type") == "object") collect_schema_keys(*sub.get("items"), path + "[]", out);
        else out.insert(path);
    }
}

static void schema_tests(const fs::path& root) {
    mj::Value schema;
    const std::string text = read(root / "docs" / "wsmfile.schema.json");
    CHECK_MSG(mj::parse(text, schema) && schema.is_obj(), "docs/wsmfile.schema.json does not parse");
    std::set<std::string> in_schema;
    collect_schema_keys(schema, "", in_schema);
    const auto keys = known_keys();
    std::set<std::string> known(keys.begin(), keys.end());
    for (auto& k : known) CHECK_MSG(in_schema.count(k), "missing from wsmfile.schema.json: " << k);
    for (auto& k : in_schema) CHECK_MSG(known.count(k), "in wsmfile.schema.json but not read by the validator: " << k);
    const std::string doc = read(root / "docs" / "wsmfile.md");
    for (auto& k : known) {
        std::string leaf = k.substr(k.find_last_of('.') + 1);
        if (leaf.size() > 2 && leaf.compare(leaf.size() - 2, 2, "[]") == 0) leaf.resize(leaf.size() - 2);
        CHECK_MSG(doc.find(leaf) != std::string::npos, "docs/wsmfile.md does not mention " << k);
    }
}

static bool same(const toml::Value& a, const toml::Value& b) {
    if (a.t != b.t) return false;
    switch (a.t) {
        case toml::Value::T::Str: return a.s == b.s;
        case toml::Value::T::Int: return a.i == b.i;
        case toml::Value::T::Float: return a.f == b.f || (a.f != a.f && b.f != b.f);
        case toml::Value::T::Bool: return a.b == b.b;
        case toml::Value::T::Arr:
            if (a.a.size() != b.a.size()) return false;
            for (size_t i = 0; i < a.a.size(); ++i) if (!same(a.a[i], b.a[i])) return false;
            return true;
        case toml::Value::T::Tab:
            if (a.tab.size() != b.tab.size()) return false;
            for (auto& kv : a.tab) { const toml::Value* o = b.get(kv.first); if (!o || !same(kv.second, *o)) return false; }
            return true;
        default: return true;
    }
}

// toml::write (wsm config show) gives back the same document, for every valid fixture and a few odd shapes.
static void writer_tests(const fs::path& dir) {
    std::vector<std::string> texts = {
        "a = 1.0\nb = -0.5e-3\nc = inf\n'odd key' = \"x\\ny\"\n[t]\nx.y = [1, [2, 3], { z = 'q' }]\n[[t.list]]\nn = 1\n[[t.list]]\n[t.list.sub]\nm = 2\n",
        "path = 'C:\\Users\\x'\nempty = []\ninl = {}\n",
    };
    for (auto& e : fs::directory_iterator(dir / "valid")) if (e.path().extension() == ".toml") texts.push_back(read(e.path()));
    for (auto& t : texts) {
        toml::Value a, b; toml::ParseError err;
        CHECK_MSG(toml::parse(t, a, err), err.message);
        const std::string out = toml::write(a);
        CHECK_MSG(toml::parse(out, b, err), err.message << " in\n" << out);
        CHECK_MSG(same(a, b), "round trip differs:\n" << out);
    }
}

static void origin_tests() {
    using wsm::http::origin_of; using wsm::http::origin_is_local;
    CHECK(origin_of("POST /api/config/apply HTTP/1.1\r\nHost: x\r\n\r\n{}").empty());
    CHECK(origin_of("POST / HTTP/1.1\r\nORIGIN:  https://evil.example \r\nHost: x\r\n\r\n") == "https://evil.example");
    CHECK(origin_of("POST / HTTP/1.1\r\nHost: x\r\n\r\nOrigin: http://127.0.0.1") .empty());   // only headers count
    using wsm::http::request_is_local;
    CHECK(request_is_local("GET /api/status HTTP/1.1\r\nHost: 127.0.0.1:17421\r\n\r\n"));
    CHECK(request_is_local("GET /api/status HTTP/1.1\r\nhost: localhost\r\n\r\n"));
    CHECK(request_is_local("GET /api/status HTTP/1.1\r\nHost: [::1]:17421\r\nSec-Fetch-Site: same-origin\r\n\r\n"));
    CHECK(request_is_local("GET /api/status HTTP/1.1\r\n\r\n"));
    CHECK(!request_is_local("GET /api/status HTTP/1.1\r\nHost: evil.example:17421\r\n\r\n"));
    CHECK(!request_is_local("GET /api/status HTTP/1.1\r\nHost: 127.0.0.1.evil.example\r\n\r\n"));
    CHECK(!request_is_local("GET /api/apps/icon HTTP/1.1\r\nHost: 127.0.0.1:17421\r\nSec-Fetch-Site: cross-site\r\n\r\n"));
    CHECK(origin_is_local(""));
    CHECK(origin_is_local("null"));
    CHECK(origin_is_local("http://127.0.0.1:17421"));
    CHECK(origin_is_local("http://localhost"));
    CHECK(origin_is_local("http://[::1]:8080"));
    CHECK(!origin_is_local("http://localhost.evil.com"));
    CHECK(!origin_is_local("http://127.0.0.1.nip.io"));
    CHECK(!origin_is_local("https://example.com"));
}

int main(int argc, char** argv) {
#ifdef WSM_SOURCE_DIR
    fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path(WSM_SOURCE_DIR);
#else
    fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path(".");
#endif
    const fs::path fixtures = root / "tests" / "fixtures" / "wsmfile";
    toml_tests();
    origin_tests();
    fixture_tests(fixtures);
    writer_tests(fixtures);
    layering_tests(fixtures);
    engine_tests(fixtures);
    cli_tests();
    schema_tests(root);
    std::cout << (failures ? "FAILED " : "ok ") << checks - failures << "/" << checks << " checks\n";
    return failures ? 1 : 0;
}
