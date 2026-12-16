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

// System Integrity Protection in the macOS VM (GET/POST /api/settings/macos, `wsm sip on|off`). wsmd keeps the choice
// and sets it in the VM's boot config; it applies after a full restart of macOS. Until the user has chosen once
// (sip_acknowledged), wsmd changes nothing. Pure (no WinUI).
public static class Sip
{
    public const string Path = "/api/settings/macos";

    // Running: what macOS runs with now (on, off, custom), "" when not known. OpenCore: null when not reported.
    public sealed record State(bool On, bool Acknowledged, bool RestartNeeded, bool Pending, string Running, bool? OpenCore, string Note)
    {
        public string Value => On ? "on" : "off";
    }

    // null when the answer holds no setting (an error, an older wsmd).
    public static State? Parse(JsonNode? j)
    {
        var sip = j.S("sip");
        if (sip is not ("on" or "off")) return null;
        var g = j.N("guest") as JsonObject;
        var note = j.S("note") is { Length: > 0 } n ? n : g.S("note") is { Length: > 0 } gn ? gn : g.S("error") ?? "";
        return new State(sip == "on", j.B("sip_acknowledged"), j.B("restart_needed") || g.B("restart_needed"), j.B("pending"),
                         g.S("running") ?? "", g.Bn("opencore"), note.Trim());
    }

    public static JsonObject Change(string value) => new() { ["sip"] = value };

    // The status line under the switch.
    public static string Line(State s)
    {
        var now = Word(s.Running);
        if (!s.Acknowledged)
            return "Not chosen yet: WSM changes nothing in macOS until you choose." + (now != null ? $" Now: {now}." : "");
        if (s.RestartNeeded)
            return (now != null ? $"Now: {now}. " : "") + $"After the next full restart of macOS: {s.Value}.";
        if (s.Pending) return "Applied when macOS next starts.";
        if (s.Note.Length > 0) return s.Note;
        if (s.OpenCore == false) return "This VM has no OpenCore boot disk, so WSM can't change SIP in it.";
        return now != null ? $"Now: {now}." : "";
    }
    static string? Word(string running) => running switch { "on" => "on", "off" => "off", "custom" => "custom (partly off)", _ => null };

    // Why there is no setting to show.
    public static string Unavailable(ApiResult r, string noService) =>
        r.Offline ? noService
        : r.Status is 404 or 405 or 501 ? "This version of WSM can't change this. Update WSM."
        : r.Error ?? "WSM didn't answer.";

    // The pros and cons, shown before every change and once until the user has chosen. Each block is a paragraph, or a
    // heading followed by its bullets.
    public const string DialogTitle = "System Integrity Protection in the macOS VM";
    public static readonly string[][] Explainer =
    {
        new[] { "WSM can turn off System Integrity Protection (SIP) inside the macOS virtual machine. Only the VM changes: Windows and its security settings are never touched." },
        new[]
        {
            "With SIP off:",
            "• WSM can switch off Apple background jobs it does not need for real (Spotlight indexing, Siri and suggestions, analytics and others). With SIP on, macOS starts many of them anyway, so WSM can only pause them after each start. This lowers idle CPU use, mostly in the first minutes after macOS starts.",
            "• Tools such as launchctl, dtrace and debuggers work on Apple's own processes, and protected folders outside the sealed system volume can be changed.",
            "• Some kernel extensions and boot-loader setups need it.",
        },
        new[]
        {
            "What you give up:",
            "• Malware or a faulty script inside the VM could change protected parts of macOS. The sealed system volume itself stays read-only.",
            "• Some apps and Apple services may refuse to run or behave differently with SIP off (for example some copy-protected media, Apple Account features or security-sensitive apps).",
            "• The VM is no longer in Apple's default security state, and you are responsible for what runs in it. A macOS update or csrutil in macOS Recovery can turn SIP back on.",
        },
        new[] { "The change applies after macOS is fully shut down and started again. You can change it at any time here or with \"wsm sip on|off\"." },
    };
}

// Visual effects in macOS: Liquid Glass and transparency (GET/POST /api/settings/macos "transparency", `wsm glass on|off`).
// full (the default, the switch on) or reduced (macOS's Reduce Transparency, in macOS and every simulator device).
// wsmd keeps the choice and applies it in macOS through `wsmg glass`; no restart needed. Pure (no WinUI).
public static class Glass
{
    public const string Path = Sip.Path;
    // Its own SettingWriter key: SIP posts to the same endpoint, and a change to one must not replace the other.
    public const string Key = Path + "#transparency";
    public const string Title = "Visual effects (Liquid Glass and transparency)";

    // What `wsmg glass status --json` said last. Macos: full, reduced or unknown.
    public sealed record Guest(string Setting, string Macos, int Simulators, int SimulatorsReduced);
    // Problem: wsmd's name (none, not_running, checking, no_wsmg, old_payload, unreachable, failed). Guest: null while
    // macOS is off or not read yet.
    public sealed record State(bool On, bool Pending, string Problem, Guest? Guest, string Note)
    {
        public string Value => On ? "full" : "reduced";
    }

    // null when the answer holds no setting (an error, a wsmd without this setting).
    public static State? Parse(JsonNode? j)
    {
        var t = j.N("transparency") as JsonObject;
        var setting = t.S("setting");
        if (setting is not ("full" or "reduced")) return null;
        var g = t.N("guest") as JsonObject;
        var guest = g == null ? null
            : new Guest(g.S("setting") ?? "", g.S("macos") ?? "unknown", Math.Max(0, g.I("simulators")), Math.Max(0, g.I("simulators_reduced")));
        return new State(setting == "full", t.B("pending"), t.S("problem") is { Length: > 0 } p ? p : "none", guest, (t.S("note") ?? "").Trim());
    }

    public static JsonObject Change(string value) => new() { ["transparency"] = value };

    // The status line under the switch: wsmd's note, else what macOS has now.
    public static string Line(State s)
    {
        if (s.Note.Length > 0) return s.Note;
        if (s.Problem == "checking") return "Checking macOS…";
        if (s.Pending) return s.Guest == null ? "Applied when macOS next starts." : "Not applied in macOS yet.";
        if (s.Guest is not { } g) return "";
        var line = g.Macos switch { "full" => "Now in macOS: on.", "reduced" => "Now in macOS: transparency reduced.", _ => "" };
        if (g.Simulators > 0)
            line += (line.Length > 0 ? " " : "") + $"Simulator devices with reduced transparency: {g.SimulatorsReduced} of {g.Simulators}.";
        return line;
    }

    // Why there is no setting to show.
    public static string Unavailable(ApiResult r, string noService) =>
        r.Offline ? noService
        : r.Status is 404 or 405 or 501 || (r.Fresh && r.Error == null) ? "This version of WSM can't change this. Update WSM."
        : r.Error ?? "WSM didn't answer.";

    // A check for SettingWriter.Apply: the GET answer's transparency.setting (an object, so ReadBack can't compare it).
    public static SettingWriter.Verify ReadBack(Func<string, Task<ApiResult>> get, string value) => async () =>
    {
        var r = await get(Path);
        if (r.Offline || r.Json is not JsonObject) return null;
        var got = Parse(r.Json)?.Value;
        return got == value ? null : $"WSM took the change, but the visual effects setting reads back as {got ?? "nothing"} instead of {value}.";
    };

    public static string Done(string value) =>
        (value == "full" ? "Visual effects on" : "Transparency reduced") + ". Mac apps pick it up when reopened, simulator apps when relaunched.";

    // The pros and cons, shown before every change. Each block is a paragraph, or a heading followed by its bullets.
    public const string DialogTitle = "Visual effects in macOS";
    public static string Ok(bool on) => on ? "Turn on visual effects" : "Reduce transparency";
    public static readonly string[][] Explainer =
    {
        new[] { "Liquid Glass and transparency in macOS and in the iOS simulator. Only the Mac changes, never Windows." },
        new[]
        {
            "With visual effects on:",
            "• macOS looks like a real Mac, with Liquid Glass in the macOS UI and in simulator apps.",
            "• Apps made for iOS 26 look the way they do on a phone.",
        },
        new[]
        {
            "What it costs:",
            "• A little more GPU and CPU work in the VM.",
            "• More of the screen changes, so the desktop stream to Windows can use a bit more bandwidth.",
            "• Possible visual glitches with the virtual GPU.",
        },
        new[] { "No restart of macOS needed: Mac apps pick it up when they are reopened (or log out and in), simulator apps when they are relaunched. You can also use \"wsm glass on|off\"." },
    };
}
