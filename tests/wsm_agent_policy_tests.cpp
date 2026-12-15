// Agent switches and the activity log (src/wsm-runtime/include/wsm/agent_policy.hpp). Pure (std::filesystem
// in a temporary folder): runs anywhere.
#include "wsm/agent_policy.hpp"
#include <iostream>
using namespace wsm::runtime;
using namespace wsm::runtime::agent;
namespace fs = std::filesystem;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    // Defaults: everything an agent needs to work is on; power and snapshots are off.
    {
        Policy p;
        CHECK(p.allows("run") && p.allows("files_read") && p.allows("files_write") && p.allows("ui") && p.allows("apps") && p.allows("clipboard"));
        CHECK(!p.allows("power") && !p.allows("snapshots"));
        CHECK(!p.allows("nonsense"));
        CHECK(p.on.size() == permissions().size());
        p.set("mcp", false);
        CHECK(!p.allows("run") && !p.allows("mcp"));
    }
    // Parsing, writing, updating.
    {
        Policy p = parse_policy("{\"run\":false,\"power\":true,\"bogus\":true,\"ui\":\"yes\"}");
        CHECK(!p.get("run") && p.get("power") && p.get("ui") && !p.get("bogus"));
        CHECK(parse_policy("junk").get("run") && !parse_policy("[]").get("power"));
        Policy q = parse_policy(policy_json(p));
        CHECK(policy_json(q) == policy_json(p));
        mj::Value v;
        CHECK(mj::parse(policy_json(p), v) && v.is_obj() && v.o.size() == permissions().size());

        Policy u;
        CHECK(apply_update(u, "{\"snapshots\":true,\"run\":false}") && u.get("snapshots") && !u.get("run"));
        const std::string before = policy_json(u);
        CHECK(!apply_update(u, "{\"snapshots\":false,\"bogus\":true}"));   // all or nothing
        CHECK(!apply_update(u, "{\"run\":1}"));
        CHECK(!apply_update(u, "{}"));
        CHECK(!apply_update(u, "[true]"));
        CHECK(policy_json(u) == before);
    }
    // Summaries.
    {
        CHECK(summarize("  a\n\tb   c  ") == "a b c");
        CHECK(summarize("bad \xFF byte") == "bad \xEF\xBF\xBD byte");
        const std::string longs(500, 'x');
        CHECK(summarize(longs).size() == 200 && summarize(longs).substr(197) == "...");
        std::string euros;
        for (int i = 0; i < 100; ++i) euros += "\xE2\x82\xAC";   // 3 bytes each
        const std::string s = summarize(euros, 20);
        CHECK(s.size() <= 20 && macshell::valid_utf8(s) && s.substr(s.size() - 3) == "...");
        CHECK(summarize("", 10).empty());
    }
    // Lines.
    {
        Activity a{1700000000123, "mcp", "mac_run", "git \"status\"\n", true, 812, "claude-code"};
        Activity b;
        CHECK(parse_activity(activity_line(a), b));
        CHECK(b.t == a.t && b.via == "mcp" && b.tool == "mac_run" && b.summary == "git \"status\"" && b.ok && b.ms == 812 && b.client == "claude-code");
        CHECK(!parse_activity("{\"t\":1}", b));
        CHECK(!parse_activity("nope", b));
        CHECK(activity_line(a).find('\n') == std::string::npos);
    }
    // The file: append, newest first, rotation.
    {
        std::error_code ec;
        const fs::path dir = fs::temp_directory_path() / ("wsm-agent-test-" + std::to_string(now_ms()));
        const fs::path log = dir / "logs" / "agent-activity.jsonl";
        CHECK(recent_activity(log, 5).empty());
        for (int i = 0; i < 10; ++i) CHECK(append_activity(log, Activity{i, "cli", "exec", "n" + std::to_string(i), i % 2 == 0, i, ""}, 250));
        // Rotated at 250 bytes: the newest entries come first, across both files.
        CHECK(fs::exists(log) && fs::exists(fs::path(log.string() + ".1")));
        auto r = recent_activity(log, 4);
        CHECK(r.size() == 4 && r[0].summary == "n9" && r[1].summary == "n8" && r[3].summary == "n6");
        auto all = recent_activity(log, 100);
        CHECK(!all.empty() && all.size() < 10);   // the oldest went with the second rotation
        for (size_t i = 1; i < all.size(); ++i) CHECK(all[i].t < all[i - 1].t);
        { std::ofstream f(log, std::ios::app); f << "garbage\n"; }
        CHECK(recent_activity(log, 1).size() == 1);
        const std::string j = activity_json(recent_activity(log, 3));
        mj::Value v;
        CHECK(mj::parse(j, v) && v.is_arr() && v.a.size() == 3);

        // The switches file.
        const fs::path pf = dir / "config" / "agent.json";
        CHECK(load_policy(pf).get("run"));
        Policy p;
        p.set("power", true);
        p.set("run", false);
        CHECK(save_policy(pf, p));
        Policy back = load_policy(pf);
        CHECK(back.get("power") && !back.get("run"));
        CHECK(!fs::exists(fs::path(pf.string() + ".tmp")));
        fs::remove_all(dir, ec);
    }
    CHECK(mcp_add_command("C:\\Program Files\\WSM\\wsm.exe") == "claude mcp add wsm -- \"C:\\Program Files\\WSM\\wsm.exe\" mcp");

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "agent policy tests passed\n";
    return 0;
}
