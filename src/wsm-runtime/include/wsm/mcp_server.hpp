// `wsm mcp`: the Mac as a set of MCP tools for AI agents (docs/agents.md).
//
// JSON-RPC 2.0, one message per line on stdin/stdout (the MCP stdio transport). The server is pure: every
// effect goes through Backend (the Windows one is in src/wsm-runtime/src/agent_cli.cpp; the tests use a fake
// that runs the Mac-side scripts with /bin/sh). Every tool call is checked against the user's switches
// (agent_policy.hpp) and recorded in the activity log, refused or not.
//
// Commands, files and apps go over WSM's ssh connection; the screen tools go through `wsmg ui`, which asks
// the WSM helper in the user's Mac session to do them (an ssh session can't see the screen).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "wsm/agent_policy.hpp"
#include "wsm/mac_shell.hpp"
#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // base64

namespace wsm::runtime::mcp {

// ---------------------------------------------------------------- output capture
// Keeps the first and the last max/2 bytes of a stream, so a long build log still shows how it ended.
class OutputCap {
public:
    explicit OutputCap(size_t max) : half_(max / 2) {}
    void add(const char* p, size_t n) {
        total_ += n;
        for (size_t i = 0; i < n; ++i) {
            if (head_.size() < half_) { head_ += p[i]; continue; }
            if (half_ == 0) continue;
            if (tail_.size() < half_) tail_ += p[i];
            else { tail_[pos_] = p[i]; pos_ = (pos_ + 1) % half_; }
        }
    }
    void add(const std::string& s) { add(s.data(), s.size()); }
    bool cut() const { return total_ > head_.size() + tail_.size(); }
    uint64_t total() const { return total_; }
    std::string text() const {
        const std::string tail = tail_.size() < half_ ? tail_ : tail_.substr(pos_) + tail_.substr(0, pos_);
        if (!cut()) return head_ + tail;
        return head_ + "\n[... " + std::to_string(total_ - head_.size() - tail.size()) + " bytes not shown ...]\n" + tail;
    }
private:
    size_t half_;
    std::string head_, tail_;
    size_t pos_ = 0;
    uint64_t total_ = 0;
};

// ---------------------------------------------------------------- what the server needs from Windows
struct RunResult {
    bool started = false;      // false: ssh could not be run at all (error says why)
    int exit_code = -1;        // the Mac command's; 255 when ssh could not connect
    std::string out, err;      // as captured (OutputCap::text)
    bool out_cut = false, err_cut = false, timed_out = false;
    std::string error;
};

struct Backend {
    virtual ~Backend() = default;
    virtual agent::Policy policy() = 0;                    // read fresh for every call: the Manager may change it
    virtual std::string status() = 0;                      // GET /api/vm/status, "" when wsmd isn't running
    // Wakes a resting Mac (always) or starts a stopped one (when may_start) and waits until commands work.
    virtual bool ensure_ready(bool may_start, int timeout_s, std::string& why) = 0;
    virtual bool power(const std::string& action, std::string& message) = 0;   // start sleep wake stop
    // `remote` is a POSIX sh line for the Mac (macshell::remote_command); `input` goes to its stdin.
    virtual RunResult run(const std::string& remote, const std::string& input, int timeout_s, size_t max_each) = 0;
    virtual bool snapshots(const std::string& action, const std::string& name, std::string& json, std::string& message) = 0;
    virtual void record(const agent::Activity& a) = 0;
    virtual int64_t now_ms() { return agent::now_ms(); }
};

// ---------------------------------------------------------------- small JSON pieces
inline std::string jstr(const std::string& s) { return mj::quote(macshell::utf8_clean(s)); }
inline std::string jbool(bool b) { return b ? "true" : "false"; }
// A JSON-RPC id back as it came (string or number).
inline std::string dump_id(const mj::Value* id) {
    if (!id) return "null";
    if (id->t == mj::Value::T::Str) return jstr(id->s);
    if (id->t == mj::Value::T::Num) {
        if (std::isfinite(id->n) && std::floor(id->n) == id->n && std::fabs(id->n) < 9.007199254740992e15) {
            char b[32]; std::snprintf(b, sizeof b, "%.0f", id->n); return b;
        }
        char b[40]; std::snprintf(b, sizeof b, "%.17g", id->n); return b;
    }
    return "null";
}
inline std::string text_block(const std::string& t) { return "{\"type\":\"text\",\"text\":" + jstr(t) + "}"; }
inline std::string image_block(const std::string& b64, const std::string& mime) {
    return "{\"type\":\"image\",\"data\":" + mj::quote(b64) + ",\"mimeType\":" + mj::quote(mime) + "}";
}

// Re-serializes a parsed value (guest JSON passed through), cleaned.
inline std::string dump(const mj::Value& v, int depth = 0) {
    using T = mj::Value::T;
    if (depth > 64) return "null";
    switch (v.t) {
        case T::Null: return "null";
        case T::Bool: return jbool(v.b);
        case T::Num: {
            if (!std::isfinite(v.n)) return "null";
            char b[40];
            if (std::floor(v.n) == v.n && std::fabs(v.n) < 9.007199254740992e15) std::snprintf(b, sizeof b, "%.0f", v.n);
            else std::snprintf(b, sizeof b, "%.17g", v.n);
            return b;
        }
        case T::Str: return jstr(v.s);
        case T::Arr: {
            std::string o = "[";
            for (size_t i = 0; i < v.a.size(); ++i) o += (i ? "," : "") + dump(v.a[i], depth + 1);
            return o + "]";
        }
        case T::Obj: {
            std::string o = "{";
            for (size_t i = 0; i < v.o.size(); ++i) o += (i ? "," : "") + jstr(v.o[i].first) + ":" + dump(v.o[i].second, depth + 1);
            return o + "}";
        }
    }
    return "null";
}

// ---------------------------------------------------------------- Mac paths in a remote command
// One path as one sh word: a Mac path (absolute, ~, or relative to the home folder) or a Windows path on a
// shared drive. False (with why) for anything else.
inline bool path_word(const std::string& p, std::string& word, std::string& why) {
    if (p.empty()) { why = "path is empty"; return false; }
    if (p.size() > 4096 || p.find('\0') != std::string::npos) { why = "path is not valid"; return false; }
    if (macshell::is_windows_path(p) || p.rfind("\\\\", 0) == 0) {
        const std::string m = macshell::to_mac_path(p, "wsm");
        if (m.empty()) { why = p + " is not on a drive shared with the Mac"; return false; }
        word = "\"$HOME\"/" + macshell::sh_quote(m.substr(std::string("/Users/wsm/").size()));
        return true;
    }
    if (p == "~") { word = "\"$HOME\""; return true; }
    if (p.rfind("~/", 0) == 0) { word = "\"$HOME\"/" + macshell::sh_quote(p.substr(2)); return true; }
    if (p[0] == '/') { word = macshell::sh_quote(p); return true; }
    word = "\"$HOME\"/" + macshell::sh_quote(p);
    return true;
}
// The guest dispatcher, as installed by the payload.
inline const char* wsmg() { return "\"$HOME/bin/wsmg\""; }

// ---------------------------------------------------------------- tools
struct Tool {
    const char* name;
    const char* title;
    const char* permission;   // agent_policy key
    const char* description;
    const char* schema;       // inputSchema
    bool read_only, destructive, idempotent;
    bool needs_mac;           // ensure_ready first
};

inline const std::vector<Tool>& tools() {
    static const std::vector<Tool> t = {
        {"mac_status", "Mac status", "mcp",
         "Whether macOS is running in WSM, and its size. Call this first when other tools say the Mac isn't ready.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, true, false},
        {"mac_power", "Start, rest or shut down the Mac", "power",
         "start: boot macOS (or wake it). sleep: pause it (keeps everything in memory). stop: shut macOS down cleanly.",
         R"({"type":"object","properties":{"action":{"type":"string","enum":["start","wake","sleep","stop"]}},"required":["action"],"additionalProperties":false})",
         false, true, false, false},
        {"mac_run", "Run a command on the Mac", "run",
         "Runs one shell line in macOS (zsh login shell, as the Mac user; Homebrew is on PATH) and returns its exit code, "
         "stdout and stderr. cwd is a Mac folder (~ allowed) or a Windows folder on a shared drive (C:\\src maps to "
         "~/Windows/C/src); the default is the home folder. Windows drives are shared with the Mac at ~/Windows/<letter>. "
         "Long output keeps its beginning and end. Not interactive: nothing can be typed into the command except stdin.",
         R"({"type":"object","properties":{"command":{"type":"string","description":"A shell line, e.g. \"git status && make test\""},"cwd":{"type":"string"},"stdin":{"type":"string"},"timeout_s":{"type":"integer","minimum":1,"maximum":3600,"default":120}},"required":["command"],"additionalProperties":false})",
         false, true, false, true},
        {"mac_read_file", "Read a Mac file", "files_read",
         "Reads a file on the Mac (a Mac path, ~/..., or a Windows path on a shared drive). Text comes back as text; "
         "anything else as base64. Use offset and max_bytes for big files.",
         R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer","minimum":0,"default":0},"max_bytes":{"type":"integer","minimum":1,"maximum":8388608,"default":262144}},"required":["path"],"additionalProperties":false})",
         true, false, true, true},
        {"mac_write_file", "Write a Mac file", "files_write",
         "Creates or replaces a file on the Mac (or appends to it). Missing folders are created. content is text, or "
         "base64 with encoding \"base64\".",
         R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"},"encoding":{"type":"string","enum":["utf-8","base64"],"default":"utf-8"},"append":{"type":"boolean","default":false}},"required":["path","content"],"additionalProperties":false})",
         false, true, false, true},
        {"mac_list_dir", "List a Mac folder", "files_read",
         "The names in a folder on the Mac; folders end with /. Hidden files are included.",
         R"({"type":"object","properties":{"path":{"type":"string","default":"~"}},"additionalProperties":false})",
         true, false, true, true},
        {"mac_apps", "Mac apps that are running", "apps",
         "The apps running on the Mac: bundle id, name, whether it is frontmost or hidden, and its window count.",
         R"({"type":"object","properties":{},"additionalProperties":false})", true, false, true, true},
        {"mac_app", "Open, show, hide or quit a Mac app", "apps",
         "open: launch an app by bundle id (com.apple.Safari) or name (Safari). activate: bring it to the front. "
         "hide. quit: asks the app to quit (it may ask to save).",
         R"({"type":"object","properties":{"action":{"type":"string","enum":["open","activate","hide","quit"]},"app":{"type":"string"}},"required":["action","app"],"additionalProperties":false})",
         false, true, false, true},
        {"mac_screenshot", "Screenshot of the Mac", "ui",
         "A PNG of the Mac screen, or of one app's front window. The answer says where the picture is on the screen, in "
         "the points mac_ui_click takes.",
         R"({"type":"object","properties":{"app":{"type":"string","description":"bundle id; default: the whole screen"},"max_size":{"type":"integer","minimum":200,"maximum":4096,"default":1568}},"additionalProperties":false})",
         true, false, true, true},
        {"mac_ui_tree", "Accessibility tree of a Mac app", "ui",
         "The windows, buttons, fields and text of an app (default: the frontmost), each with an id for mac_ui_click and "
         "its frame in screen points.",
         R"({"type":"object","properties":{"app":{"type":"string"},"depth":{"type":"integer","minimum":1,"maximum":30,"default":12},"max_nodes":{"type":"integer","minimum":1,"maximum":3000,"default":400}},"additionalProperties":false})",
         true, false, true, true},
        {"mac_ui_click", "Click in a Mac app", "ui",
         "Presses an element from mac_ui_tree (id), or clicks at screen point x,y.",
         R"({"type":"object","properties":{"app":{"type":"string"},"id":{"type":"string"},"x":{"type":"number"},"y":{"type":"number"},"button":{"type":"string","enum":["left","right"],"default":"left"},"double":{"type":"boolean","default":false}},"additionalProperties":false})",
         false, true, false, true},
        {"mac_ui_type", "Type text on the Mac", "ui",
         "Types text into the focused field of the app (default: the frontmost).",
         R"({"type":"object","properties":{"text":{"type":"string"},"app":{"type":"string"}},"required":["text"],"additionalProperties":false})",
         false, true, false, true},
        {"mac_ui_key", "Press keys on the Mac", "ui",
         "Presses a key combination, e.g. cmd+s, cmd+shift+t, return, escape, tab, up, f5.",
         R"({"type":"object","properties":{"keys":{"type":"string"},"app":{"type":"string"}},"required":["keys"],"additionalProperties":false})",
         false, true, false, true},
        {"mac_clipboard", "The Mac clipboard", "clipboard",
         "get: the text on the Mac clipboard. set: puts text on it.",
         R"({"type":"object","properties":{"action":{"type":"string","enum":["get","set"]},"text":{"type":"string"}},"required":["action"],"additionalProperties":false})",
         false, false, false, true},
        {"mac_snapshots", "Snapshots of the Mac", "snapshots",
         "list: the snapshots of the Mac's disk. create: takes one now (name optional). Restoring is left to the user.",
         R"({"type":"object","properties":{"action":{"type":"string","enum":["list","create"]},"name":{"type":"string"}},"required":["action"],"additionalProperties":false})",
         false, false, false, false},
    };
    return t;
}
inline const Tool* find_tool(const std::string& name) {
    for (const auto& t : tools()) if (name == t.name) return &t;
    return nullptr;
}
inline std::string permission_title(const std::string& key) {
    for (const auto& p : agent::permissions()) if (key == p.key) return p.title;
    return key;
}

inline const char* const kProtocolVersions[] = {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};

// ---------------------------------------------------------------- the server
struct ToolResult {
    std::vector<std::string> content;   // content blocks (JSON)
    std::string structured;             // an object (JSON), or ""
    bool error = false;
    std::string summary;                // for the activity log
};

class Server {
public:
    Server(Backend& b, std::string version) : b_(b), version_(std::move(version)) {}

    // One message in; the line to write back ("" for notifications and anything that needs no answer).
    std::string handle(const std::string& line) {
        mj::Value msg;
        if (line.size() > 64 * 1024 * 1024 || !mj::parse(line, msg)) return error_reply(nullptr, -32700, "Parse error");
        if (!msg.is_obj()) return error_reply(nullptr, -32600, "Invalid Request");   // batches are not part of MCP since 2025-06-18
        const mj::Value* id = msg.get("id");
        const std::string method = msg.str("method");
        if (method.empty()) return "";   // a response to something we never sent
        const bool request = id && (id->t == mj::Value::T::Str || id->t == mj::Value::T::Num);
        if (!request) {
            if (id && id->t != mj::Value::T::Null) return error_reply(nullptr, -32600, "Invalid Request");
            if (method == "notifications/initialized") initialized_ = true;
            return "";
        }
        const mj::Value* params = msg.get("params");
        if (params && !params->is_obj()) return error_reply(id, -32602, "params must be an object");
        static const mj::Value empty_obj = [] { mj::Value v; v.t = mj::Value::T::Obj; return v; }();
        const mj::Value& p = params ? *params : empty_obj;
        if (method == "initialize") return reply(id, initialize(p));
        if (method == "ping") return reply(id, "{}");
        if (method == "tools/list") return reply(id, list_tools());
        if (method == "tools/call") {
            const std::string name = p.str("name");
            const Tool* t = find_tool(name);
            if (!t) return error_reply(id, -32602, "Unknown tool: " + name);
            const mj::Value* args = p.get("arguments");
            if (args && !args->is_obj() && args->t != mj::Value::T::Null) return error_reply(id, -32602, "arguments must be an object");
            return reply(id, call(*t, args && args->is_obj() ? *args : empty_obj));
        }
        return error_reply(id, -32601, "Method not found: " + method);
    }

    bool initialized() const { return initialized_; }
    const std::string& client() const { return client_; }

private:
    Backend& b_;
    std::string version_, client_;
    bool initialized_ = false;

    static std::string reply(const mj::Value* id, const std::string& result) {
        return "{\"jsonrpc\":\"2.0\",\"id\":" + dump_id(id) + ",\"result\":" + result + "}";
    }
    static std::string error_reply(const mj::Value* id, int code, const std::string& message) {
        return "{\"jsonrpc\":\"2.0\",\"id\":" + dump_id(id) + ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":" + jstr(message) + "}}";
    }

    std::string initialize(const mj::Value& p) {
        const std::string asked = p.str("protocolVersion");
        std::string v = kProtocolVersions[0];
        for (const char* s : kProtocolVersions) if (asked == s) v = s;
        if (const mj::Value* ci = p.get("clientInfo")) client_ = agent::summarize(ci->str("name"), 64);
        return "{\"protocolVersion\":" + jstr(v) + ",\"capabilities\":{\"tools\":{\"listChanged\":false}},\"serverInfo\":{\"name\":\"wsm\",\"title\":\"WSM (macOS on Windows)\",\"version\":" +
               jstr(version_) + "},\"instructions\":" +
               jstr("These tools reach the macOS that WSM runs on this Windows PC. The Windows drives are shared with the Mac "
                    "at ~/Windows/<letter> (C:\\src is ~/Windows/C/src), so a Windows project can be built and run on the "
                    "Mac in place. Some tools may be turned off by the user in WSM (Developer > Agents).") +
               "}";
    }

    std::string list_tools() {
        const agent::Policy pol = b_.policy();
        std::string o = "{\"tools\":[";
        bool first = true;
        if (pol.get("mcp"))
            for (const auto& t : tools()) {
                if (!pol.allows(t.permission)) continue;
                o += std::string(first ? "" : ",") + "{\"name\":" + jstr(t.name) + ",\"title\":" + jstr(t.title) +
                     ",\"description\":" + jstr(t.description) + ",\"inputSchema\":" + t.schema +
                     ",\"annotations\":{\"title\":" + jstr(t.title) + ",\"readOnlyHint\":" + jbool(t.read_only) +
                     ",\"destructiveHint\":" + jbool(t.destructive) + ",\"idempotentHint\":" + jbool(t.idempotent) +
                     ",\"openWorldHint\":false}}";
                first = false;
            }
        return o + "]}";
    }

    static std::string result_json(const ToolResult& r) {
        std::string o = "{\"content\":[";
        for (size_t i = 0; i < r.content.size(); ++i) o += (i ? "," : "") + r.content[i];
        o += "]";
        if (!r.structured.empty()) o += ",\"structuredContent\":" + r.structured;
        if (r.error) o += ",\"isError\":true";
        return o + "}";
    }
    static ToolResult fail(const std::string& why, const std::string& summary = {}) {
        ToolResult r;
        r.content.push_back(text_block(why));
        r.error = true;
        r.summary = summary.empty() ? why : summary;
        return r;
    }

    std::string call(const Tool& t, const mj::Value& args) {
        const int64_t t0 = b_.now_ms();
        ToolResult r;
        const agent::Policy pol = b_.policy();
        if (!pol.allows(t.permission)) {
            const std::string which = pol.get("mcp") ? "\"" + permission_title(t.permission) + "\"" : "agent access";
            r = fail("The user has turned off " + which + " for agents in WSM (Developer > Agents).", "refused: turned off");
        } else {
            std::string why;
            if (t.needs_mac && !b_.ensure_ready(pol.allows("power"), 180, why)) r = fail(why.empty() ? "macOS isn't ready." : why, "Mac not ready");
            else r = dispatch(t, args);
        }
        agent::Activity a;
        a.t = t0;
        a.via = "mcp";
        a.tool = t.name;
        a.summary = r.summary;
        a.ok = !r.error;
        a.ms = b_.now_ms() - t0;
        a.client = client_;
        b_.record(a);
        return result_json(r);
    }

    // ------------------------------------------------ arguments
    struct Args {
        const mj::Value& v;
        std::string err;
        bool str(const char* k, std::string& out, bool required) {
            const mj::Value* x = v.get(k);
            if (!x || x->t == mj::Value::T::Null) { if (required) err = std::string(k) + " is required"; return !required; }
            if (x->t != mj::Value::T::Str) { err = std::string(k) + " must be a string"; return false; }
            out = x->s;
            return true;
        }
        bool num(const char* k, double& out, double lo, double hi) {
            const mj::Value* x = v.get(k);
            if (!x || x->t == mj::Value::T::Null) return true;
            if (x->t != mj::Value::T::Num || !std::isfinite(x->n) || x->n < lo || x->n > hi) {
                err = std::string(k) + " must be a number from " + fmt(lo) + " to " + fmt(hi);
                return false;
            }
            out = x->n;
            return true;
        }
        bool integer(const char* k, int64_t& out, int64_t lo, int64_t hi) {
            double d = static_cast<double>(out);
            if (!num(k, d, static_cast<double>(lo), static_cast<double>(hi))) return false;
            if (std::floor(d) != d) { err = std::string(k) + " must be a whole number"; return false; }
            out = static_cast<int64_t>(d);
            return true;
        }
        bool boolean(const char* k, bool& out) {
            const mj::Value* x = v.get(k);
            if (!x || x->t == mj::Value::T::Null) return true;
            if (x->t != mj::Value::T::Bool) { err = std::string(k) + " must be true or false"; return false; }
            out = x->b;
            return true;
        }
        bool oneof(const char* k, std::string& out, std::initializer_list<const char*> allowed, bool required) {
            if (!str(k, out, required)) return false;
            if (out.empty() && !required) return true;
            for (const char* a : allowed) if (out == a) return true;
            std::string list;
            for (const char* a : allowed) list += (list.empty() ? "" : ", ") + std::string(a);
            err = std::string(k) + " must be one of: " + list;
            return false;
        }
        static std::string fmt(double d) { char b[32]; std::snprintf(b, sizeof b, "%g", d); return b; }
    };
    static bool bundle_ok(const std::string& b) {
        if (b.empty() || b.size() > 255) return false;
        for (unsigned char c : b) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
        return true;
    }
    // --app as words for a wsmg ui command line, or "" (default: the frontmost app).
    static bool app_flag(Args& a, std::string& flag) {
        std::string app;
        if (!a.str("app", app, false)) return false;
        if (app.empty()) return true;
        if (!bundle_ok(app)) { a.err = "app must be a bundle id, like com.apple.Safari"; return false; }
        flag = " --app " + macshell::sh_quote(app);
        return true;
    }

    // A command's failure as a tool error: the Mac's own words when it gave some.
    static ToolResult run_failed(const RunResult& rr, const std::string& what) {
        if (!rr.started) return fail(rr.error.empty() ? "Could not reach the Mac." : rr.error, what + ": not started");
        if (rr.timed_out) return fail(what + " timed out.", what + ": timed out");
        std::string msg = agent::summarize(rr.err, 2000);
        if (rr.exit_code == 255 && msg.empty()) msg = "Could not connect to the Mac.";
        if (rr.exit_code == 127 && msg.empty()) msg = "WSM's Mac helper (wsmg) is missing. Reinstall the guest payload from WSM (Settings > Updates).";
        if (msg.empty()) msg = what + " failed (exit code " + std::to_string(rr.exit_code) + ").";
        return fail(msg, what + ": exit " + std::to_string(rr.exit_code));
    }
    // A wsmg ui/apps command that prints one JSON object (or array).
    ToolResult run_json(const std::string& remote, const std::string& input, const std::string& summary, size_t max = 4 * 1024 * 1024, int timeout_s = 60) {
        RunResult rr = b_.run(remote, input, timeout_s, max);
        if (!rr.started || rr.timed_out || rr.exit_code != 0) { ToolResult f = run_failed(rr, summary); f.summary = summary + " (failed)"; return f; }
        mj::Value v;
        std::string body = rr.out;
        while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
        if (rr.out_cut || !mj::parse(body, v)) return fail("The Mac sent an answer WSM couldn't read.", summary + " (bad answer)");
        ToolResult r;
        r.structured = v.is_obj() ? dump(v) : "{\"items\":" + dump(v) + "}";
        r.content.push_back(text_block(dump(v)));
        r.summary = summary;
        return r;
    }

    ToolResult dispatch(const Tool& t, const mj::Value& argv) {
        Args a{argv, {}};
        const std::string name = t.name;
        auto bad = [&](const std::string& s) { return fail(a.err.empty() ? s : a.err, "bad arguments"); };

        if (name == "mac_status") {
            const std::string s = b_.status();
            if (s.empty()) return fail("WSM's background service isn't running. Start WSM on Windows.", "status: no service");
            const macshell::VmStatus st = macshell::parse_status(s);
            if (!st.ok) return fail("WSM's background service gave no status.", "status: bad answer");
            ToolResult r;
            r.structured = macshell::status_json(st, 0);
            r.content.push_back(text_block(macshell::status_text(st)));
            r.summary = "status: " + st.state;
            return r;
        }
        if (name == "mac_power") {
            std::string action;
            if (!a.oneof("action", action, {"start", "wake", "sleep", "stop"}, true)) return bad("");
            std::string msg;
            const bool ok = b_.power(action, msg);
            ToolResult r;
            r.content.push_back(text_block(msg.empty() ? (ok ? "Done." : "Failed.") : msg));
            r.error = !ok;
            r.summary = action;
            return r;
        }
        if (name == "mac_run") {
            std::string command, cwd, input;
            int64_t timeout = 120;
            if (!a.str("command", command, true) || !a.str("cwd", cwd, false) || !a.str("stdin", input, false) ||
                !a.integer("timeout_s", timeout, 1, 3600))
                return bad("");
            if (command.find('\0') != std::string::npos || command.empty()) return fail("command is empty", "bad arguments");
            macshell::Request req;
            req.script = command;
            req.cd = cwd;
            req.home = cwd.empty();
            RunResult rr = b_.run(macshell::remote_command(req), input, static_cast<int>(timeout), 100 * 1024);
            if (!rr.started) return fail(rr.error.empty() ? "Could not reach the Mac." : rr.error, command);
            ToolResult r;
            r.summary = command;
            r.error = rr.timed_out || rr.exit_code != 0;
            std::string text;
            if (rr.timed_out) text = "Timed out after " + std::to_string(timeout) + " s; the command was stopped.\n";
            else text = "exit code " + std::to_string(rr.exit_code) + "\n";
            if (!rr.out.empty()) text += "--- stdout ---\n" + rr.out + (rr.out.back() == '\n' ? "" : "\n");
            if (!rr.err.empty()) text += "--- stderr ---\n" + rr.err + (rr.err.back() == '\n' ? "" : "\n");
            r.content.push_back(text_block(text));
            r.structured = "{\"exit_code\":" + std::to_string(rr.exit_code) + ",\"stdout\":" + jstr(rr.out) + ",\"stderr\":" + jstr(rr.err) +
                           ",\"timed_out\":" + jbool(rr.timed_out) + ",\"truncated\":" + jbool(rr.out_cut || rr.err_cut) + "}";
            return r;
        }
        if (name == "mac_read_file") {
            std::string path, word, why;
            int64_t offset = 0, max = 262144;
            if (!a.str("path", path, true) || !a.integer("offset", offset, 0, INT64_C(1) << 50) || !a.integer("max_bytes", max, 1, 8388608)) return bad("");
            if (!path_word(path, word, why)) return fail(why, "read " + path);
            const std::string remote = "f=" + word + "; if [ ! -f \"$f\" ]; then printf '%s\\n' \"not a file: $f\" >&2; exit 2; fi; "
                                       "s=$(wc -c < \"$f\") || exit 1; printf '%s\\n' $s; tail -c +" + std::to_string(offset + 1) +
                                       " \"$f\" | head -c " + std::to_string(max);
            RunResult rr = b_.run(remote, "", 120, static_cast<size_t>(max) * 2 + 128);
            if (!rr.started || rr.timed_out || rr.exit_code != 0) return run_failed(rr, "read " + path);
            const size_t nl = rr.out.find('\n');
            if (nl == std::string::npos || rr.out_cut) return fail("The Mac sent an answer WSM couldn't read.", "read " + path);
            const int64_t size = std::atoll(rr.out.substr(0, nl).c_str());
            const std::string data = rr.out.substr(nl + 1);
            const bool text = macshell::valid_utf8(data) && data.find('\0') == std::string::npos;
            const bool more = offset + static_cast<int64_t>(data.size()) < size;
            ToolResult r;
            r.summary = "read " + path;
            r.content.push_back(text_block(text ? data : nt::b64_encode_str(data)));
            if (more || !text || offset > 0)
                r.content.push_back(text_block("[" + std::string(text ? "" : "base64; ") + "bytes " + std::to_string(offset) + " to " +
                                               std::to_string(offset + static_cast<int64_t>(data.size())) + " of " + std::to_string(size) + "]"));
            r.structured = "{\"path\":" + jstr(path) + ",\"size\":" + std::to_string(size) + ",\"offset\":" + std::to_string(offset) +
                           ",\"bytes\":" + std::to_string(data.size()) + ",\"encoding\":" + (text ? "\"utf-8\"" : "\"base64\"") +
                           ",\"truncated\":" + jbool(more) + "}";
            return r;
        }
        if (name == "mac_write_file") {
            std::string path, content, enc = "utf-8", word, why;
            bool append = false;
            if (!a.str("path", path, true) || !a.str("content", content, true) || !a.oneof("encoding", enc, {"utf-8", "base64"}, false) ||
                !a.boolean("append", append))
                return bad("");
            std::string bytes = content;
            if (enc == "base64" && !nt::b64_decode_strict(content, bytes)) return fail("content is not valid base64", "write " + path);
            if (bytes.size() > 8 * 1024 * 1024) return fail("content is over 8 MB", "write " + path);
            if (!path_word(path, word, why)) return fail(why, "write " + path);
            const std::string remote = "f=" + word + "; if [ -d \"$f\" ]; then printf '%s\\n' \"is a folder: $f\" >&2; exit 2; fi; "
                                       "mkdir -p -- \"$(dirname -- \"$f\")\" && cat " + (append ? ">>" : ">") + " \"$f\" && wc -c < \"$f\"";
            RunResult rr = b_.run(remote, bytes, 120, 4096);
            const std::string summary = (append ? "append " : "write ") + path + " (" + std::to_string(bytes.size()) + " bytes)";
            if (!rr.started || rr.timed_out || rr.exit_code != 0) { ToolResult f = run_failed(rr, "write " + path); f.summary = summary + " failed"; return f; }
            const int64_t size = std::atoll(rr.out.c_str());
            ToolResult r;
            r.summary = summary;
            r.content.push_back(text_block("Wrote " + std::to_string(bytes.size()) + " bytes to " + path + " (now " + std::to_string(size) + " bytes)."));
            r.structured = "{\"path\":" + jstr(path) + ",\"written\":" + std::to_string(bytes.size()) + ",\"size\":" + std::to_string(size) + "}";
            return r;
        }
        if (name == "mac_list_dir") {
            std::string path = "~", word, why;
            if (!a.str("path", path, false)) return bad("");
            if (path.empty()) path = "~";
            if (!path_word(path, word, why)) return fail(why, "list " + path);
            RunResult rr = b_.run("cd -- " + word + " && ls -1Ap", "", 60, 1024 * 1024);
            if (!rr.started || rr.timed_out || rr.exit_code != 0) return run_failed(rr, "list " + path);
            std::string items, text;
            size_t n = 0, i = 0;
            while (i < rr.out.size() && n < 5000) {
                size_t j = rr.out.find('\n', i);
                if (j == std::string::npos) j = rr.out.size();
                std::string e = rr.out.substr(i, j - i);
                i = j + 1;
                if (e.empty() || e.rfind("[... ", 0) == 0) continue;
                const bool dir = e.back() == '/';
                items += std::string(n ? "," : "") + "{\"name\":" + jstr(dir ? e.substr(0, e.size() - 1) : e) + ",\"folder\":" + jbool(dir) + "}";
                text += e + "\n";
                ++n;
            }
            ToolResult r;
            r.summary = "list " + path;
            r.content.push_back(text_block(text.empty() ? "(empty)" : text + (rr.out_cut ? "[the list was cut]\n" : "")));
            r.structured = "{\"path\":" + jstr(path) + ",\"entries\":[" + items + "],\"truncated\":" + jbool(rr.out_cut || n >= 5000) + "}";
            return r;
        }
        if (name == "mac_apps") return run_json(std::string(wsmg()) + " apps --json", "", "apps");
        if (name == "mac_app") {
            std::string action, app;
            if (!a.oneof("action", action, {"open", "activate", "hide", "quit"}, true) || !a.str("app", app, true)) return bad("");
            const std::string summary = action + " " + app;
            std::string remote;
            if (action == "open") {
                if (app.empty() || app.size() > 255 || app.find('\0') != std::string::npos) return fail("app is not valid", summary);
                remote = bundle_ok(app) && app.find('.') != std::string::npos ? "open -b " + macshell::sh_quote(app) : "open -a " + macshell::sh_quote(app);
            } else {
                if (!bundle_ok(app)) return fail("app must be a bundle id, like com.apple.Safari (see mac_apps)", summary);
                remote = std::string(wsmg()) + " apps-raw " + action + " " + macshell::sh_quote(app);
            }
            RunResult rr = b_.run(remote, "", 60, 64 * 1024);
            if (rr.started && !rr.timed_out && rr.exit_code == 3 && action != "open") return fail(app + " is not running.", summary + ": not running");
            if (rr.started && !rr.timed_out && rr.exit_code == 4) return fail(app + " is never quit by WSM.", summary + ": protected");
            if (!rr.started || rr.timed_out || rr.exit_code != 0) return run_failed(rr, summary);
            ToolResult r;
            r.summary = summary;
            r.content.push_back(text_block("Done."));
            return r;
        }
        if (name == "mac_screenshot") {
            std::string flag;
            int64_t max = 1568;
            if (!app_flag(a, flag) || !a.integer("max_size", max, 200, 4096)) return bad("");
            ToolResult j = run_json(std::string(wsmg()) + " ui screenshot --base64 --max " + std::to_string(max) + flag, "",
                                    "screenshot" + (flag.empty() ? std::string() : flag.substr(6)), 48 * 1024 * 1024, 60);
            if (j.error) return j;
            mj::Value v;
            if (!mj::parse(j.structured, v) || !v.is_obj() || v.str("png_b64").empty()) return fail("The Mac sent no picture.", j.summary + " (no picture)");
            ToolResult r;
            r.summary = j.summary;
            r.content.push_back(image_block(v.str("png_b64"), "image/png"));
            // Everything but the picture, for the agent to map picture pixels to screen points.
            std::string geo = "{";
            for (const auto& [k, val] : v.o) if (k != "png_b64") geo += (geo.size() > 1 ? "," : "") + jstr(k) + ":" + dump(val);
            geo += "}";
            r.structured = geo;
            r.content.push_back(text_block(geo));
            return r;
        }
        if (name == "mac_ui_tree") {
            std::string flag;
            int64_t depth = 12, nodes = 400;
            if (!app_flag(a, flag) || !a.integer("depth", depth, 1, 30) || !a.integer("max_nodes", nodes, 1, 3000)) return bad("");
            return run_json(std::string(wsmg()) + " ui tree --depth " + std::to_string(depth) + " --max " + std::to_string(nodes) + flag, "",
                            "tree" + (flag.empty() ? std::string() : flag.substr(6)));
        }
        if (name == "mac_ui_click") {
            std::string flag, id, button = "left";
            double x = NAN, y = NAN;
            bool dbl = false;
            if (!app_flag(a, flag) || !a.str("id", id, false) || !a.num("x", x, -100000, 100000) || !a.num("y", y, -100000, 100000) ||
                !a.oneof("button", button, {"left", "right"}, false) || !a.boolean("double", dbl))
                return bad("");
            if (button.empty()) button = "left";
            std::string target;
            if (!id.empty()) {
                for (unsigned char c : id) if (!std::isdigit(c) && c != '.') return fail("id must come from mac_ui_tree (like 0.2.5)", "bad arguments");
                target = " --id " + id;
            } else if (std::isfinite(x) && std::isfinite(y)) {
                target = " --at " + Args::fmt(x) + "," + Args::fmt(y);
            } else {
                return fail("Give id (from mac_ui_tree) or both x and y.", "bad arguments");
            }
            return run_json(std::string(wsmg()) + " ui click" + flag + target + (button == "right" ? " --right" : "") + (dbl ? " --double" : ""), "",
                            "click" + target.substr(1) + (flag.empty() ? std::string() : " in" + flag.substr(6)));
        }
        if (name == "mac_ui_type") {
            std::string flag, text;
            if (!app_flag(a, flag) || !a.str("text", text, true)) return bad("");
            if (text.size() > 20000) return fail("text is over 20000 bytes", "bad arguments");
            // What was typed is never logged: it may be a password.
            return run_json(std::string(wsmg()) + " ui type --stdin" + flag, text, "type " + std::to_string(text.size()) + " bytes");
        }
        if (name == "mac_ui_key") {
            std::string flag, keys;
            if (!app_flag(a, flag) || !a.str("keys", keys, true)) return bad("");
            if (keys.empty() || keys.size() > 64) return fail("keys is not valid", "bad arguments");
            for (unsigned char c : keys) if (!(std::isalnum(c) || c == '+' || c == '-' || c == '_')) return fail("keys looks like cmd+shift+t", "bad arguments");
            return run_json(std::string(wsmg()) + " ui key" + flag + " " + macshell::sh_quote(keys), "", "key " + keys);
        }
        if (name == "mac_clipboard") {
            std::string action, text;
            if (!a.oneof("action", action, {"get", "set"}, true) || !a.str("text", text, action == "set")) return bad("");
            if (action == "get") {
                RunResult rr = b_.run("LANG=en_US.UTF-8 pbpaste", "", 30, 2 * 1024 * 1024);
                if (!rr.started || rr.timed_out || rr.exit_code != 0) return run_failed(rr, "clipboard get");
                ToolResult r;
                r.summary = "clipboard get";
                r.content.push_back(text_block(rr.out));
                r.structured = "{\"text\":" + jstr(rr.out) + ",\"truncated\":" + jbool(rr.out_cut) + "}";
                return r;
            }
            if (text.size() > 8 * 1024 * 1024) return fail("text is over 8 MB", "bad arguments");
            RunResult rr = b_.run("LANG=en_US.UTF-8 pbcopy", text, 30, 4096);
            const std::string summary = "clipboard set (" + std::to_string(text.size()) + " bytes)";
            if (!rr.started || rr.timed_out || rr.exit_code != 0) return run_failed(rr, summary);
            ToolResult r;
            r.summary = summary;
            r.content.push_back(text_block("Done."));
            return r;
        }
        if (name == "mac_snapshots") {
            std::string action, sname;
            if (!a.oneof("action", action, {"list", "create"}, true) || !a.str("name", sname, false)) return bad("");
            if (sname.size() > 64) return fail("name is over 64 characters", "bad arguments");
            std::string json, msg;
            const bool ok = b_.snapshots(action, sname, json, msg);
            ToolResult r;
            r.summary = "snapshots " + action + (sname.empty() ? "" : " " + sname);
            r.error = !ok;
            mj::Value v;
            if (ok && !json.empty() && mj::parse(json, v)) {
                r.structured = v.is_obj() ? dump(v) : "{\"items\":" + dump(v) + "}";
                r.content.push_back(text_block(dump(v)));
            } else {
                r.content.push_back(text_block(msg.empty() ? (ok ? "Done." : "Failed.") : msg));
            }
            return r;
        }
        return fail("Unknown tool", "unknown");
    }
};

}  // namespace wsm::runtime::mcp
