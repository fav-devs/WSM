using System.Text.Json.Nodes;
namespace WsmManager;

// What the "Running on the Mac" page and the guest-tools row on General show, decided from wsmd's JSON. No WinUI here,
// so tests/manager-winui runs it on any OS. The texts match the web Manager (src/wsm-manager/app.js), which stays the
// reference: GET /api/mac/apps (docs/mac-apps-mirroring.md), GET /api/companion/log (docs/companion.md) and
// GET /api/guest/status (docs/guest-bundle.md).
public static class MacApps
{
    public static string Plural(int n, string one, string many) => $"{n} {(n == 1 ? one : many)}";

    // ---------- running apps ----------
    // "known" is missing from a wsmd without the running-apps model, false until macOS has reported.
    public static bool Supported(JsonNode? r) => r.Bn("known") != null;
    public static bool Known(JsonNode? r) => r.Bn("known") == true;
    // Background-only helpers ("prohibited") are summed up in one row, not listed.
    // Entries that aren't objects are skipped (wsmd's JSON is hand-written; never trust a field's type).
    static IEnumerable<JsonNode> All(JsonNode? r) => r.A("apps").Items().Where(a => a is JsonObject);
    public static List<JsonNode> Shown(JsonNode? r) => All(r).Where(a => a.S("policy") != "prohibited").ToList();
    public static List<JsonNode> Helpers(JsonNode? r) => All(r).Where(a => a.S("policy") == "prohibited").ToList();
    // The number on the navigation item: apps you'd recognize, none while macOS hasn't reported.
    public static int Count(JsonNode? r) => Known(r) ? Shown(r).Count : 0;

    public static string Name(JsonNode a) => a.S("name") is { Length: > 0 } n ? n : a.S("bundle") ?? "";
    public static string Where(JsonNode a)
    {
        int host = a.I("windows_on_host"), mac = a.I("mac_windows", -1);
        if (host > 0) return $"{Plural(host, "window", "windows")} on Windows";
        if (a.S("policy") == "accessory") return "In the Mac menu bar";
        if (mac == 0) return "No windows open";
        if (mac > 0) return $"{Plural(mac, "window", "windows")} on the Mac";
        return "";
    }
    public static bool CanHide(JsonNode a) => a.S("policy") == "regular" && !a.B("hidden");
    public static bool CanQuit(JsonNode a) => a.B("can_quit");

    // The line above the list; "" when the list itself says it all.
    public static string Note(JsonNode? r, bool offline)
    {
        if (offline) return Wsm.NoService;
        if (!Supported(r)) return "Not available in this version of WSM.";
        if (!Known(r)) return "macOS isn't running, or WSM hasn't heard from it yet. Apps appear here a few seconds after macOS starts.";
        if (All(r).Any()) return "";
        return "No apps are open on the Mac.";
    }

    // A failed POST /api/mac/apps/{activate,hide,quit}.
    public static string ActionError(string? error, string name) => error switch
    {
        "mac not connected" => "macOS isn't running.",
        "not running" => $"{name} isn't running any more.",
        "protected" => $"WSM doesn't quit {name}: macOS needs it.",
        _ => "That didn't work. Try again in a moment.",
    };

    // ---------- WSM Companion log ----------
    public static string Ago(double ms)
    {
        if (ms < 0 || double.IsNaN(ms)) return "never";
        var s = (long)Math.Round(ms / 1000);
        if (s < 5) return "just now";
        if (s < 60) return $"{s} s ago";
        var m = (long)Math.Round(s / 60.0);
        if (m < 60) return $"{m} min ago";
        return $"{(long)Math.Round(m / 60.0)} h ago";
    }
    public static string Kind(string? kind) => kind switch
    {
        "app" => "Open a Windows app", "window" => "Show a Windows window", "file" => "Open a file",
        "folder" => "Open a folder", "url" => "Open a link", _ => "Request",
    };
    public static bool Allowed(JsonNode e) => e.S("outcome") == "allowed";
    public static string Outcome(JsonNode e) => Allowed(e) ? "Done" : $"Refused: {e.S("outcome") ?? "unknown"}";
    // null when the log is there; else why not.
    public static string? LogUnavailable(JsonNode? r, bool offline) =>
        offline ? Wsm.NoService : r.A("log") != null ? null
        : r.S("error") == "companion off" ? "WSM Companion is turned off on this PC." : "Not available in this version of WSM.";
    // The newest first, at most `max`. "when" is empty when wsmd sent no now_ms.
    public static List<(string When, string What, string Outcome, bool Ok)> Log(JsonNode? r, int max = 8)
    {
        var now = r.N("now_ms") is JsonValue ? r.D("now_ms", double.NaN) : double.NaN;
        return r.A("log").Items().Where(e => e is JsonObject).Reverse().Take(max)
            .Select(e => (double.IsNaN(now) ? "" : Ago(Math.Max(0, now - e.D("at"))), Kind(e.S("kind")), Outcome(e), Allowed(e))).ToList();
    }

    // ---------- WSM tools in macOS (the guest payload) ----------
    public sealed record GuestView(string Note, string Version, bool CheckEnabled, string CheckText,
                                   bool ShowUpdate, string UpdateText, bool ShowReinstall, bool Poll);
    // null when this wsmd has no guest updater.
    public static GuestView? Guest(JsonNode? g, Func<long, string>? date = null)
    {
        if (g.N("host_version") == null) return null;
        date ??= ms => DateTimeOffset.FromUnixTimeMilliseconds(ms).LocalDateTime.ToString("g");
        var gi = g.N("guest"); var b = g.N("bundle");
        bool busy = g.B("busy"), installed = gi.B("installed");
        string text;
        if (busy) text = "Working in macOS. Installing can take a few minutes.";
        else text = g.S("action") switch
        {
            "none" => "Up to date." + (g.D("checked_ms") > 0 ? $" Checked {date((long)g.D("checked_ms"))}." : ""),
            "install" => installed ? $"Version {b.S("version") ?? ""} is ready to install." : "Not installed in macOS yet.",
            "guest_unreachable" => "macOS isn't running. WSM checks when it starts.",
            "host_too_old" => $"These tools need WSM {b.S("min_host_version") ?? ""} or later.",
            "no_bundle" => "This copy of WSM has no macOS tools to install.",
            _ => g.S("reason") is { Length: > 0 } reason && reason != "not checked yet" ? reason : "Not checked yet.",
        };
        var last = g.N("last");
        if (!busy && last.B("ran") && last.I("exit_code") != 0)
            text += $" The last install didn't finish: {(last.S("message") is { Length: > 0 } m ? m : "error " + last.I("exit_code"))}.";
        return new GuestView(text, installed ? gi.S("version") ?? "" : "", !busy, busy ? "Working" : "Check now",
                             !busy && g.S("action") == "install", installed ? "Update" : "Install",
                             !busy && g.S("action") == "none" && installed, busy);
    }
    public static string GuestJobError(ApiResult r) => r.Error == "busy" ? "WSM is already working on it." : "That didn't start. Try again in a moment.";
}
