// `wsm mcp` (src/wsm-runtime/include/wsm/mcp_server.hpp): the JSON-RPC exchange, the tool list, the switches,
// the activity records, and each tool. The fake backend runs the Mac-side shell lines for real through
// /bin/sh, in a temporary "Mac home" with a fake ~/bin/wsmg, so file reads and writes, folders, exit codes
// and stdin are exercised end to end. POSIX only for the shell part.
#include "wsm/mcp_server.hpp"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
using namespace wsm::runtime;
using namespace wsm::runtime::mcp;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static void spit(const std::string& p, const std::string& s) { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << s; }

struct Fake : Backend {
    std::string home;
    agent::Policy pol;
    std::string status_body = "{\"state\":\"ready\",\"guest_connected\":true,\"vcpus\":4,\"ram_mb\":8192}";
    bool ready = true, may_start_seen = false;
    int ensure_calls = 0, runs = 0;
    std::string last_remote, last_input, power_action, snap_action, snap_name;
    std::vector<agent::Activity> log;
    int64_t clock = 1000;

    agent::Policy policy() override { return pol; }
    std::string status() override { return status_body; }
    bool ensure_ready(bool may_start, int, std::string& why) override {
        ++ensure_calls;
        may_start_seen = may_start;
        if (!ready) why = "macOS is shut down. Start it in WSM, or allow agents to start it.";
        return ready;
    }
    bool power(const std::string& action, std::string& message) override { power_action = action; message = "ok " + action; return true; }
    RunResult run(const std::string& remote, const std::string& input, int, size_t max_each) override {
        ++runs;
        last_remote = remote;
        last_input = input;
        RunResult r;
#if defined(_WIN32)
        r.error = "no /bin/sh";
        return r;
#else
        spit(home + "/.cmd", remote);
        spit(home + "/.in", input);
        const std::string q = macshell::sh_quote(home);
        const std::string cmd = "cd " + q + " && HOME=" + q + " SHELL=/bin/sh /bin/sh " + q + "/.cmd < " + q + "/.in > " + q + "/.out 2> " + q + "/.err";
        const int st = std::system(cmd.c_str());
        r.started = true;
        r.exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        OutputCap o(max_each), e(max_each);
        o.add(slurp(home + "/.out"));
        e.add(slurp(home + "/.err"));
        r.out = o.text();
        r.err = e.text();
        r.out_cut = o.cut();
        r.err_cut = e.cut();
        clock += 7;
        return r;
#endif
    }
    bool snapshots(const std::string& action, const std::string& name, std::string& json, std::string&) override {
        snap_action = action;
        snap_name = name;
        json = action == "list" ? "[{\"name\":\"before-upgrade\",\"bytes\":123}]" : "{\"created\":\"x\"}";
        return true;
    }
    void record(const agent::Activity& a) override { log.push_back(a); }
    int64_t now_ms() override { return clock; }
};

static int next_id = 1;
static mj::Value rpc(Server& s, const std::string& method, const std::string& params = "{}") {
    const std::string line = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(next_id++) + ",\"method\":\"" + method + "\",\"params\":" + params + "}";
    const std::string out = s.handle(line);
    mj::Value v;
    if (!mj::parse(out, v)) { std::cerr << "unparsable reply: " << out << "\n"; ++failures; }
    if (!macshell::valid_utf8(out)) { std::cerr << "reply is not UTF-8\n"; ++failures; }
    if (out.find('\n') != std::string::npos) { std::cerr << "reply has a newline\n"; ++failures; }
    return v;
}
static mj::Value call(Server& s, const std::string& tool, const std::string& args = "{}") {
    mj::Value v = rpc(s, "tools/call", "{\"name\":\"" + tool + "\",\"arguments\":" + args + "}");
    const mj::Value* r = v.get("result");
    if (!r) { std::cerr << "no result for " << tool << "\n"; ++failures; return {}; }
    return *r;
}
static bool is_error(const mj::Value& r) { return r.boolean("isError", false); }
static std::string text0(const mj::Value& r) {
    const mj::Value* c = r.get("content");
    return c && c->is_arr() && !c->a.empty() ? c->a[0].str("text") : std::string();
}
static const mj::Value& sc(const mj::Value& r) {
    static const mj::Value none;
    const mj::Value* s = r.get("structuredContent");
    return s ? *s : none;
}
static std::vector<std::string> tool_names(const mj::Value& reply) {
    std::vector<std::string> n;
    const mj::Value* r = reply.get("result");
    const mj::Value* t = r ? r->get("tools") : nullptr;
    if (t && t->is_arr()) for (const auto& x : t->a) n.push_back(x.str("name"));
    return n;
}
static bool has(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& x : v) if (x == s) return true;
    return false;
}

int main() {
    // Output capture keeps both ends.
    {
        OutputCap c(10);
        c.add("0123456789abcdefghij");
        CHECK(c.cut() && c.total() == 20 && c.text() == "01234\n[... 10 bytes not shown ...]\nfghij");
        OutputCap d(10);
        d.add("01234");
        d.add("567");
        CHECK(!d.cut() && d.text() == "01234567");
        OutputCap e(10);
        e.add("0123456789");
        CHECK(!e.cut() && e.text() == "0123456789");
        OutputCap z(0);
        z.add("abc");
        CHECK(z.cut() && z.text().find("3 bytes not shown") != std::string::npos);
    }
    // JSON pieces.
    {
        mj::Value v;
        CHECK(mj::parse("7", v) && dump_id(&v) == "7");
        CHECK(mj::parse("-1.5", v) && dump_id(&v) == "-1.5");
        CHECK(mj::parse("\"a\\\"b\"", v) && dump_id(&v) == "\"a\\\"b\"");
        CHECK(dump_id(nullptr) == "null");
        CHECK(mj::parse("{\"a\":[1,true,null,\"x\"],\"b\":{}}", v) && dump(v) == "{\"a\":[1,true,null,\"x\"],\"b\":{}}");
        std::string w, why;
        CHECK(path_word("C:\\src\\a b", w, why) && w == "\"$HOME\"/'Windows/C/src/a b'");
        CHECK(path_word("~", w, why) && w == "\"$HOME\"");
        CHECK(path_word("~/x", w, why) && w == "\"$HOME\"/'x'");
        CHECK(path_word("/etc/hosts", w, why) && w == "'/etc/hosts'");
        CHECK(path_word("notes.txt", w, why) && w == "\"$HOME\"/'notes.txt'");
        CHECK(!path_word("\\\\nas\\x", w, why) && why.find("not on a drive shared") != std::string::npos);
        CHECK(!path_word("", w, why));
    }

    Fake fb;
#if !defined(_WIN32)
    {
        const char* td = std::getenv("TMPDIR");
        std::string base = std::string(td && *td ? td : "/tmp") + "/wsm-mcp-XXXXXX";
        std::vector<char> buf(base.begin(), base.end());
        buf.push_back('\0');
        if (!mkdtemp(buf.data())) { std::cerr << "mkdtemp failed\n"; return 1; }
        fb.home = buf.data();
        mkdir((fb.home + "/bin").c_str(), 0755);
        mkdir((fb.home + "/Windows").c_str(), 0755);
        mkdir((fb.home + "/Windows/C").c_str(), 0755);
        mkdir((fb.home + "/Windows/C/src").c_str(), 0755);
        // A stand-in for the guest dispatcher: records its arguments and stdin, answers like the real one.
        spit(fb.home + "/bin/wsmg",
             "#!/bin/sh\n"
             "printf '%s\\n' \"$*\" > \"$HOME/.wsmg-args\"\n"
             "case \"$1 $2\" in\n"
             "  'apps --json') echo '[{\"bundle\":\"com.apple.Safari\",\"name\":\"Safari\",\"active\":true}]' ;;\n"
             "  'apps-raw quit') [ \"$3\" = com.apple.Safari ] && exit 0; echo 'wsm_apps: not running' >&2; exit 3 ;;\n"
             "  'apps-raw activate') exit 0 ;;\n"
             "  'ui screenshot') echo '{\"png_b64\":\"iVBORw0KGgo=\",\"x\":0,\"y\":25,\"width\":1440,\"height\":875,\"pixel_width\":1440,\"pixel_height\":875}' ;;\n"
             "  'ui tree') echo '{\"app\":\"com.apple.TextEdit\",\"nodes\":3,\"tree\":{\"id\":\"0\",\"role\":\"AXWindow\",\"children\":[]}}' ;;\n"
             "  'ui type') cat > \"$HOME/.typed\"; echo '{\"ok\":true}' ;;\n"
             "  'ui key'|'ui click') echo '{\"ok\":true}' ;;\n"
             "  *) echo \"wsmg: unknown $1\" >&2; exit 2 ;;\n"
             "esac\n");
        chmod((fb.home + "/bin/wsmg").c_str(), 0755);
    }
#endif
    Server s(fb, "1.2.3");

    // The handshake.
    {
        mj::Value v = rpc(s, "initialize", "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"claude-code\",\"version\":\"2\"}}");
        const mj::Value* r = v.get("result");
        CHECK(v.str("jsonrpc") == "2.0" && v.num("id", 0) == 1);
        CHECK(r && r->str("protocolVersion") == "2025-06-18");
        CHECK(r && r->get("capabilities") && r->get("capabilities")->get("tools"));
        CHECK(r && r->get("serverInfo") && r->get("serverInfo")->str("name") == "wsm" && r->get("serverInfo")->str("version") == "1.2.3");
        CHECK(r && r->str("instructions").find("~/Windows") != std::string::npos);
        CHECK(s.client() == "claude-code");
        v = rpc(s, "initialize", "{\"protocolVersion\":\"1999-01-01\"}");
        CHECK(v.get("result") && v.get("result")->str("protocolVersion") == kProtocolVersions[0]);
        CHECK(!s.initialized());
        CHECK(s.handle("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").empty());
        CHECK(s.initialized());
        CHECK(s.handle("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":3}}").empty());
        CHECK(s.handle("{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{}}").empty());   // a response: nothing to say
        v = rpc(s, "ping");
        CHECK(v.get("result") && v.get("result")->is_obj());
    }
    // Errors.
    {
        mj::Value v;
        CHECK(mj::parse(s.handle("{not json"), v) && v.get("error") && v.get("error")->num("code", 0) == -32700 && v.get("id")->t == mj::Value::T::Null);
        CHECK(mj::parse(s.handle("[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]"), v) && v.get("error")->num("code", 0) == -32600);
        CHECK(mj::parse(s.handle("{\"jsonrpc\":\"2.0\",\"id\":\"abc\",\"method\":\"resources/list\"}"), v) && v.get("error")->num("code", 0) == -32601 &&
              v.str("id") == "abc");
        v = rpc(s, "tools/call", "{\"name\":\"mac_nothing\",\"arguments\":{}}");
        CHECK(v.get("error") && v.get("error")->num("code", 0) == -32602);
        CHECK(mj::parse(s.handle("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":[1]}"), v) && v.get("error")->num("code", 0) == -32602);
        v = rpc(s, "tools/call", "{\"name\":\"mac_status\",\"arguments\":[1]}");
        CHECK(v.get("error") && v.get("error")->num("code", 0) == -32602);
    }
    // The tool list follows the switches.
    {
        auto names = tool_names(rpc(s, "tools/list"));
        CHECK(has(names, "mac_run") && has(names, "mac_read_file") && has(names, "mac_screenshot") && has(names, "mac_status"));
        CHECK(!has(names, "mac_power") && !has(names, "mac_snapshots"));
        mj::Value v = rpc(s, "tools/list");
        for (const auto& t : v.get("result")->get("tools")->a) {
            CHECK(t.get("inputSchema") && t.get("inputSchema")->str("type") == "object");
            CHECK(!t.str("description").empty() && t.get("annotations"));
        }
        fb.pol.set("run", false);
        fb.pol.set("power", true);
        names = tool_names(rpc(s, "tools/list"));
        CHECK(!has(names, "mac_run") && has(names, "mac_power"));
        fb.pol.set("mcp", false);
        CHECK(tool_names(rpc(s, "tools/list")).empty());
        fb.pol = agent::Policy{};
        CHECK(tool_names(rpc(s, "tools/list")).size() == tools().size() - 2);
    }
    // Refused calls are errors the agent can read, and are logged.
    {
        fb.log.clear();
        const int runs = fb.runs;
        mj::Value r = call(s, "mac_power", "{\"action\":\"stop\"}");
        CHECK(is_error(r) && text0(r).find("Start and stop the Mac") != std::string::npos);
        CHECK(fb.power_action.empty() && fb.runs == runs);
        CHECK(fb.log.size() == 1 && fb.log[0].tool == "mac_power" && !fb.log[0].ok && fb.log[0].via == "mcp" && fb.log[0].client == "claude-code");
        fb.pol.set("mcp", false);
        r = call(s, "mac_status");
        CHECK(is_error(r) && text0(r).find("agent access") != std::string::npos);
        fb.pol = agent::Policy{};
    }
    // Status and power.
    {
        mj::Value r = call(s, "mac_status");
        CHECK(!is_error(r) && sc(r).str("state") == "ready" && sc(r).boolean("ready", false) && text0(r).find("Running") != std::string::npos);
        fb.status_body = "";
        r = call(s, "mac_status");
        CHECK(is_error(r) && text0(r).find("isn't running") != std::string::npos);
        fb.status_body = "{\"state\":\"ready\",\"guest_connected\":true}";
        fb.pol.set("power", true);
        r = call(s, "mac_power", "{\"action\":\"sleep\"}");
        CHECK(!is_error(r) && fb.power_action == "sleep");
        r = call(s, "mac_power", "{\"action\":\"explode\"}");
        CHECK(is_error(r) && text0(r).find("must be one of") != std::string::npos);
        fb.pol = agent::Policy{};
    }
    // Not ready: the Mac tools say so and run nothing; may_start follows the power switch.
    {
        fb.ready = false;
        const int runs = fb.runs;
        mj::Value r = call(s, "mac_run", "{\"command\":\"true\"}");
        CHECK(is_error(r) && text0(r).find("shut down") != std::string::npos && fb.runs == runs && !fb.may_start_seen);
        fb.pol.set("power", true);
        call(s, "mac_run", "{\"command\":\"true\"}");
        CHECK(fb.may_start_seen);
        fb.pol = agent::Policy{};
        fb.ready = true;
    }
#if !defined(_WIN32)
    // mac_run.
    {
        mj::Value r = call(s, "mac_run", "{\"command\":\"echo hello; echo oops >&2; exit 3\"}");
        CHECK(is_error(r) && sc(r).num("exit_code", -1) == 3 && sc(r).str("stdout") == "hello\n" && sc(r).str("stderr") == "oops\n");
        CHECK(text0(r) == "exit code 3\n--- stdout ---\nhello\n--- stderr ---\noops\n");
        r = call(s, "mac_run", "{\"command\":\"pwd\",\"cwd\":\"C:\\\\src\"}");
        CHECK(!is_error(r) && sc(r).str("stdout") == fb.home + "/Windows/C/src\n");
        r = call(s, "mac_run", "{\"command\":\"pwd\"}");
        CHECK(sc(r).str("stdout") == fb.home + "\n");
        r = call(s, "mac_run", "{\"command\":\"pwd\",\"cwd\":\"D:\\\\nope\"}");
        CHECK(is_error(r) && sc(r).str("stderr").find("not on a drive shared") != std::string::npos);
        r = call(s, "mac_run", "{\"command\":\"tr a-z A-Z\",\"stdin\":\"quiet\"}");
        CHECK(sc(r).str("stdout") == "QUIET" && fb.last_input == "quiet");
        r = call(s, "mac_run", "{\"command\":\"printf 'a\\\\377b'\"}");   // a byte that isn't UTF-8 still makes valid JSON
        CHECK(!is_error(r) && sc(r).str("stdout") == "a\xEF\xBF\xBD" "b");
        r = call(s, "mac_run", "{\"command\":\"head -c 300000 /dev/zero | tr '\\\\0' x\"}");
        CHECK(sc(r).boolean("truncated", false) && sc(r).str("stdout").find("bytes not shown") != std::string::npos);
        r = call(s, "mac_run", "{\"cwd\":\"~\"}");
        CHECK(is_error(r) && text0(r) == "command is required");
        r = call(s, "mac_run", "{\"command\":\"true\",\"timeout_s\":0}");
        CHECK(is_error(r) && text0(r).find("timeout_s") != std::string::npos);
        r = call(s, "mac_run", "{\"command\":\"true\",\"timeout_s\":1.5}");
        CHECK(is_error(r) && text0(r).find("whole number") != std::string::npos);
        CHECK(fb.log.back().tool == "mac_run" && fb.log.back().summary == "bad arguments" && !fb.log.back().ok);
        call(s, "mac_run", "{\"command\":\"true\"}");
        CHECK(fb.log.back().summary == "true" && fb.log.back().ok);
    }
    // Files.
    {
        mj::Value r = call(s, "mac_write_file", "{\"path\":\"C:\\\\src\\\\new dir\\\\a.txt\",\"content\":\"h\xC3\xA9llo\\n\"}");
        CHECK(!is_error(r) && sc(r).num("written", 0) == 7 && sc(r).num("size", 0) == 7);
        CHECK(slurp(fb.home + "/Windows/C/src/new dir/a.txt") == "h\xC3\xA9llo\n");
        r = call(s, "mac_write_file", "{\"path\":\"~/Windows/C/src/new dir/a.txt\",\"content\":\"more\",\"append\":true}");
        CHECK(!is_error(r) && sc(r).num("size", 0) == 11);
        r = call(s, "mac_read_file", "{\"path\":\"C:\\\\src\\\\new dir\\\\a.txt\"}");
        CHECK(!is_error(r) && text0(r) == "h\xC3\xA9llo\nmore" && sc(r).str("encoding") == "utf-8" && !sc(r).boolean("truncated", true));
        r = call(s, "mac_read_file", "{\"path\":\"~/Windows/C/src/new dir/a.txt\",\"offset\":7,\"max_bytes\":2}");
        CHECK(text0(r) == "mo" && sc(r).boolean("truncated", false) && sc(r).num("size", 0) == 11);
        r = call(s, "mac_write_file", "{\"path\":\"bin.dat\",\"content\":\"AP8AAQ==\",\"encoding\":\"base64\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/bin.dat") == std::string("\x00\xFF\x00\x01", 4));
        r = call(s, "mac_read_file", "{\"path\":\"bin.dat\"}");
        CHECK(text0(r) == "AP8AAQ==" && sc(r).str("encoding") == "base64");
        r = call(s, "mac_write_file", "{\"path\":\"x\",\"content\":\"!!\",\"encoding\":\"base64\"}");
        CHECK(is_error(r) && text0(r).find("base64") != std::string::npos);
        r = call(s, "mac_read_file", "{\"path\":\"~/missing.txt\"}");
        CHECK(is_error(r) && text0(r).find("not a file") != std::string::npos);
        r = call(s, "mac_write_file", "{\"path\":\"~/Windows\",\"content\":\"x\"}");
        CHECK(is_error(r) && text0(r).find("is a folder") != std::string::npos);
        r = call(s, "mac_read_file", "{\"path\":\"\\\\\\\\nas\\\\share\\\\x\"}");
        CHECK(is_error(r) && text0(r).find("not on a drive shared") != std::string::npos);
        // A name with quotes and $ stays one literal path.
        r = call(s, "mac_write_file", "{\"path\":\"~/it's $HOME.txt\",\"content\":\"q\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/it's $HOME.txt") == "q");
        r = call(s, "mac_list_dir", "{\"path\":\"C:\\\\src\"}");
        CHECK(!is_error(r) && text0(r) == "new dir/\n");
        const mj::Value* e = sc(r).get("entries");
        CHECK(e && e->is_arr() && e->a.size() == 1 && e->a[0].str("name") == "new dir" && e->a[0].boolean("folder", false));
        r = call(s, "mac_list_dir", "{\"path\":\"~/nope\"}");
        CHECK(is_error(r));
        CHECK(fb.log.back().tool == "mac_list_dir" && !fb.log.back().ok);
    }
    // Apps.
    {
        mj::Value r = call(s, "mac_apps");
        const mj::Value* items = sc(r).get("items");
        CHECK(!is_error(r) && items && items->is_arr() && items->a.size() == 1 && items->a[0].str("bundle") == "com.apple.Safari");
        r = call(s, "mac_app", "{\"action\":\"quit\",\"app\":\"com.apple.Safari\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/.wsmg-args") == "apps-raw quit com.apple.Safari\n");
        r = call(s, "mac_app", "{\"action\":\"quit\",\"app\":\"com.example.Gone\"}");
        CHECK(is_error(r) && text0(r) == "com.example.Gone is not running.");
        r = call(s, "mac_app", "{\"action\":\"hide\",\"app\":\"Safari; rm -rf ~\"}");
        CHECK(is_error(r) && text0(r).find("bundle id") != std::string::npos);
        call(s, "mac_app", "{\"action\":\"open\",\"app\":\"Text Edit\"}");
        CHECK(fb.last_remote == "open -a 'Text Edit'");
        call(s, "mac_app", "{\"action\":\"open\",\"app\":\"com.apple.TextEdit\"}");
        CHECK(fb.last_remote == "open -b 'com.apple.TextEdit'");
    }
    // The screen.
    {
        mj::Value r = call(s, "mac_screenshot", "{\"app\":\"com.apple.Safari\"}");
        const mj::Value* c = r.get("content");
        CHECK(!is_error(r) && c && c->a.size() == 2 && c->a[0].str("type") == "image" && c->a[0].str("mimeType") == "image/png" &&
              c->a[0].str("data") == "iVBORw0KGgo=");
        CHECK(sc(r).num("y", 0) == 25 && !sc(r).get("png_b64"));
        CHECK(slurp(fb.home + "/.wsmg-args") == "ui screenshot --base64 --max 1568 --app com.apple.Safari\n");
        r = call(s, "mac_ui_tree", "{\"depth\":3}");
        CHECK(!is_error(r) && sc(r).str("app") == "com.apple.TextEdit" && slurp(fb.home + "/.wsmg-args") == "ui tree --depth 3 --max 400\n");
        r = call(s, "mac_ui_click", "{\"id\":\"0.2.5\",\"double\":true}");
        CHECK(!is_error(r) && slurp(fb.home + "/.wsmg-args") == "ui click --id 0.2.5 --double\n");
        r = call(s, "mac_ui_click", "{\"x\":100.5,\"y\":20,\"button\":\"right\",\"app\":\"com.apple.Finder\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/.wsmg-args") == "ui click --app com.apple.Finder --at 100.5,20 --right\n");
        r = call(s, "mac_ui_click", "{\"x\":1}");
        CHECK(is_error(r));
        r = call(s, "mac_ui_click", "{\"id\":\"0;reboot\"}");
        CHECK(is_error(r));
        r = call(s, "mac_ui_type", "{\"text\":\"hunter2 $(id)\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/.typed") == "hunter2 $(id)");
        CHECK(fb.log.back().summary == "type 13 bytes");   // never the text itself
        r = call(s, "mac_ui_key", "{\"keys\":\"cmd+shift+t\"}");
        CHECK(!is_error(r) && slurp(fb.home + "/.wsmg-args") == "ui key cmd+shift+t\n");
        r = call(s, "mac_ui_key", "{\"keys\":\"cmd+$(x)\"}");
        CHECK(is_error(r));
    }
    // Snapshots (off by default).
    {
        mj::Value r = call(s, "mac_snapshots", "{\"action\":\"list\"}");
        CHECK(is_error(r) && fb.snap_action.empty());
        fb.pol.set("snapshots", true);
        r = call(s, "mac_snapshots", "{\"action\":\"list\"}");
        const mj::Value* items = sc(r).get("items");
        CHECK(!is_error(r) && items && items->a.size() == 1 && items->a[0].str("name") == "before-upgrade");
        r = call(s, "mac_snapshots", "{\"action\":\"create\",\"name\":\"agent\"}");
        CHECK(!is_error(r) && fb.snap_action == "create" && fb.snap_name == "agent");
        fb.pol = agent::Policy{};
    }
    // Every call was logged with its timing.
    {
        bool timed = false;
        for (const auto& a : fb.log) { CHECK(!a.tool.empty() && a.t > 0 && a.ms >= 0); if (a.ms > 0) timed = true; }
        CHECK(timed);
    }
    {
        std::string rm = "rm -rf " + macshell::sh_quote(fb.home);
        CHECK(std::system(rm.c_str()) == 0);
    }
#endif

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "mcp server tests passed\n";
    return 0;
}
