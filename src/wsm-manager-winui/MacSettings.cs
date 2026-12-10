// Mac > Settings (docs/wsm-menu.md): the Mac's WSM switches, the same list as `wsmg settings` and the WSM menu on
// the Mac, from GET /api/guest/settings; changes and actions with POST. The list comes from the Mac, so a newer
// guest payload's settings appear without a Manager update. Pure (no WinUI): tests/manager-winui/unit.
using System.Text.Json.Nodes;
namespace WsmManager;

public static class MacSettings
{
    public sealed record Setting(string Id, string Kind, string Title, string Detail, string Value, IReadOnlyList<string> Choices)
    {
        public bool Available => Value != "unavailable";
        public bool IsChoice => Kind == "choice";
        public bool On => Value == "on";
    }
    public sealed record Action(string Id, string Title, string Detail);
    public sealed record View(IReadOnlyList<Setting> Settings, IReadOnlyList<Action> Actions);
    // What the top of the page says: a badge and, when there is nothing to show, why.
    public sealed record Status(string Badge, string Tone, string Note);

    public const string Path = "/api/guest/settings";
    public const int ChangeTimeoutMs = 190_000;   // wsmd gives a change 180 s (the link router registers an app)

    // null when the answer holds no list (an error, an older wsmd).
    public static View? Parse(JsonNode? j)
    {
        if (j == null || !j.B("ok") || j.A("settings") is not { } list) return null;
        var settings = list.Items()
            .Where(s => s is JsonObject && !string.IsNullOrEmpty(s.S("id")) && s.S("kind") is "toggle" or "choice")
            .Select(s => new Setting(s.S("id")!, s.S("kind")!, s.S("title") is { Length: > 0 } t ? t : s.S("id")!, s.S("detail") ?? "",
                                     s.S("value") is { Length: > 0 } v ? v : "unavailable",
                                     s.A("choices").Items().Select(c => c.GetValueKind() == System.Text.Json.JsonValueKind.String ? c.GetValue<string>() : "")
                                      .Where(c => c.Length > 0).ToList()))
            .Where(s => !s.IsChoice || s.Choices.Count > 0)
            .ToList();
        var actions = j.A("actions").Items()
            .Where(a => a is JsonObject && !string.IsNullOrEmpty(a.S("id")))
            .Select(a => new Action(a.S("id")!, a.S("title") is { Length: > 0 } t ? t : a.S("id")!, a.S("detail") ?? ""))
            .ToList();
        return new View(settings, actions);
    }

    public static Status StatusOf(ApiResult r, View? v, string noService)
    {
        if (r.Offline) return new("Waiting for WSM", "busy", noService);
        if (v != null)
        {
            int on = v.Settings.Count(s => !s.IsChoice && s.On);
            return new(on == 0 ? "All off" : $"{on} on", on == 0 ? "neutral" : "good", "");
        }
        if (r.Status == 404 || r.Status == 405) return new("Not in this version", "neutral", "This version of WSM can't show the Mac's settings.");
        var e = r.Error ?? "";
        if (e.Contains("not running")) return new("Mac is off", "neutral", "Start macOS to see and change these settings.");
        if (e.Contains("not installed") || e.Contains("too old"))
            return new("Not on the Mac yet", "neutral", "WSM's tools aren't on the Mac yet. They install by themselves when macOS starts; check again in a minute.");
        return new("Couldn't read", "bad", e.Length > 0 ? e : "The Mac didn't answer.");
    }

    public static JsonObject Change(string id, string value) => new() { ["id"] = id, ["value"] = value };
    public static JsonObject Run(string id) => new() { ["action"] = id };

    // The friendly name of a choice; notification content has its own words.
    public static string ChoiceTitle(string setting, string choice) => (setting, choice) switch
    {
        ("notify-content", "full") => "Title and text",
        ("notify-content", "title") => "Title only",
        ("notify-content", "none") => "Only the app's name",
        _ => choice.Length == 0 ? "" : char.ToUpperInvariant(choice[0]) + choice[1..].Replace('-', ' '),
    };

    public static string Glyph(string id) => id switch
    {
        "notifications" => "",
        "notify-content" => "",
        "links" => "",
        "apps" => "",
        "companion" => "",
        "restart-helpers" => "",
        "doctor" => "",
        "memory-headroom" or "memory-shrink" => "\uE964",
        _ => "",
    };

    // A question before a change that is hard to see undone, or null.
    public static (string Title, string Text, string Ok)? Confirm(string id, string value) => (id, value) switch
    {
        ("companion", "off") => ("Turn off WSM Companion?",
            "The WSM menu leaves the Mac's menu bar, with its Windows apps, folders and settings. You can turn it back on here.", "Turn off"),
        ("apps", "off") => ("Stop showing Mac apps on the taskbar?",
            "Running Mac apps, Dock badges, pictures on the clipboard, dragging files out and screen control for agents stop until you turn this back on.", "Turn off"),
        _ => null,
    };

    // What an action printed, trimmed for the page.
    public static string Report(string? output)
    {
        var t = (output ?? "").Replace("\r", "").Trim();
        if (t.Length == 0) return "Done.";
        return t.Length > 4000 ? t[..4000] + "\n…" : t;
    }

    public static string Done(Setting s, string value) => s.IsChoice
        ? $"{s.Title}: {ChoiceTitle(s.Id, value)}."
        : $"{s.Title}: {(value == "on" ? "on" : "off")}.";
}
