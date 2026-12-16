// AI agents in the Developer tab of the Apps page (docs/agents.md): the switches, the MCP command and the activity log, from
// GET /api/agent/settings and /api/agent/activity. Pure (no WinUI): unit-tested in tests/manager-winui/unit.
using System.Text.Json.Nodes;
namespace WsmManager;

public static class Agents
{
    public sealed record Permission(string Key, string Title, string Detail, bool On, bool Enabled);
    public sealed record Entry(string Title, string Detail, bool Ok);
    public sealed record View(string McpCommand, bool TerminalInstalled, bool TerminalStale, IReadOnlyList<Permission> Permissions);

    // null when this wsmd has no agent support.
    public static View? Settings(JsonNode? j)
    {
        if (j == null || !j.B("ok") || j.A("permissions") is not { } perms) return null;
        var all = perms.Items().Where(p => p is JsonObject && !string.IsNullOrEmpty(p.S("key"))).ToList();
        bool master = all.FirstOrDefault(p => p.S("key") == "mcp") is not { } m || m.B("on");
        var list = all.Select(p => new Permission(p.S("key")!, p.S("title") ?? p.S("key")!, p.S("detail") ?? "", p.B("on"),
                                                  p.S("key") == "mcp" || master)).ToList();
        var term = j.S("terminal") ?? "missing";
        return new View(j.S("mcp_command") ?? "", term is "current" or "stale", term == "stale", list);
    }

    // The body that flips one switch.
    public static JsonObject Toggle(string key, bool on) => new() { [key] = on };

    public static string Who(string? via, string? client) =>
        via == "mcp" ? string.IsNullOrEmpty(client) ? "Agent" : $"Agent ({client})" : "Command line";

    public static IReadOnlyList<Entry> Activity(JsonNode? j, double nowMs)
    {
        if (j == null || !j.B("ok")) return Array.Empty<Entry>();
        return j.A("items").Items().Where(a => a is JsonObject).Select(a =>
        {
            var ms = a.D("ms");
            var took = ms >= 1000 ? $" · {ms / 1000:0.0} s" : "";
            var tool = a.S("tool") ?? "";
            var title = a.S("summary") is { Length: > 0 } s ? s : tool;
            return new Entry(title, $"{Who(a.S("via"), a.S("client"))} · {tool} · {MacApps.Ago(nowMs - a.D("t"))}{took}", a.B("ok"));
        }).ToList();
    }

    public static string TerminalDone(string action) => action == "install"
        ? "Added. Open a new tab in Windows Terminal and pick macOS."
        : "Removed from Windows Terminal.";

    public static string ActivityNote(int n) => n == 0
        ? "Nothing yet. Agents' actions show up here."
        : $"The last {MacApps.Plural(n, "action", "actions")}, newest first. Typed text is never recorded.";
}
