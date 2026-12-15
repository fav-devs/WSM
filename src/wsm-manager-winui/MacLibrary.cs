using System.Text.Json.Nodes;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager;

// The app library (docs/app-library.md): update state per app, the update policy, and the jobs that check, update and roll
// back. GET /api/library is read when the Apps page opens, every minute while it is open, and after each job.
public static class MacLibrary
{
    public static readonly Dictionary<string, JsonNode> Apps = new();
    public static JsonNode? Settings;
    public static int Available;
    public static bool Checking, Busy;
    public static bool Supported = true;      // false: this wsmd predates the library (404)
    public static string Stage = "";
    public static event Action? Changed;

    public static JsonNode? Of(string id) => Apps.TryGetValue(id, out var n) ? n : null;
    public static bool HasUpdate(string id) => Of(id).B("update_available");

    public static async Task Refresh()
    {
        var r = await Api.Get("/api/library");
        if (r.Status == 404) { Supported = false; Changed?.Invoke(); return; }
        if (!r.Ok) return;
        Supported = true;
        Apps.Clear();
        foreach (var a in r.Json.A("apps").Items()) if (a.S("id") is { Length: > 0 } id) Apps[id] = a;
        Settings = r.Json.N("settings")?.DeepClone();
        Available = Apps.Values.Count(a => a.B("update_available"));
        Checking = r.Json.B("checking");
        Changed?.Invoke();
    }

    // Starts a library job and follows it to the end. Returns the final job JSON, or null when it failed (already reported).
    static async Task<JsonNode?> Run(string path, JsonNode body, string doing)
    {
        if (Busy) { Ui.Toast("WSM is already working on your apps. Try again when it finishes."); return null; }
        Busy = true; Stage = doing; Changed?.Invoke();
        try
        {
            var r = await Api.Post(path, body);
            if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "That didn't work.", InfoBarSeverity.Error); return null; }
            var job = r.Json.I("job");
            for (int waited = 0; waited < 3 * 3600; ++waited)
            {
                await Task.Delay(1000);
                var s = await Api.Get($"/api/library/job?id={job}");
                if (s.Offline) { Ui.Toast(Wsm.NoService, InfoBarSeverity.Error); return null; }
                if (s.Json.S("stage") is { Length: > 0 } st && st != Stage) { Stage = st; Changed?.Invoke(); }
                if (!s.Json.B("done")) continue;
                if (!s.Json.B("ok")) { Ui.Toast(s.Error ?? "That didn't work.", InfoBarSeverity.Error); return null; }
                return s.Json;
            }
            Ui.Toast("That is taking very long; WSM keeps working on it in the background.");
            return null;
        }
        finally
        {
            Busy = false; Stage = "";
            await Refresh();
        }
    }

    public static async Task CheckNow()
    {
        var j = await Run("/api/library/check", new JsonObject { ["start_vm"] = false }, "Checking for updates");
        if (j == null) return;
        var n = j.I("available");
        Ui.Toast(n == 0 ? "All your Mac apps are up to date." : $"{n} update{(n == 1 ? " is" : "s are")} available.", InfoBarSeverity.Success);
    }

    public static async Task UpdateAll()
    {
        var j = await Run("/api/library/update", new JsonObject { ["all"] = true }, "Updating apps");
        if (j != null) Ui.Toast($"{j.I("updated")} app{(j.I("updated") == 1 ? "" : "s")} updated.", InfoBarSeverity.Success);
    }

    public static async Task Update(string id, string name)
    {
        var j = await Run("/api/library/update", new JsonObject { ["id"] = id }, "Updating " + name);
        if (j != null) Ui.Toast($"{name} is up to date.", InfoBarSeverity.Success);
    }

    public static async Task Rollback(string id, string name)
    {
        if (!await Ui.Confirm($"Go back to the previous version of {name}?", $"{name} quits, and the version it had before its last update is put back.", "Go back")) return;
        var j = await Run("/api/library/rollback", new JsonObject { ["id"] = id }, "Restoring " + name);
        if (j != null) Ui.Toast($"{name}'s previous version is back.", InfoBarSeverity.Success);
    }

    // policy: "" (the default), auto, ask or off.
    public static async Task SetPolicy(string id, string policy)
    {
        var r = await Api.Post("/api/library/policy", new JsonObject { ["id"] = id, ["policy"] = policy });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "That didn't work.", InfoBarSeverity.Error);
        await Refresh();
    }

    public static async Task<bool> SaveSettings(JsonObject library, JsonObject integration)
    {
        var a = await Api.Post("/api/library/settings", library);
        var b = await Api.Post("/api/settings/integration", integration);
        await Refresh();
        if (a.Ok && b.Ok) return true;
        var bad = a.Ok ? b : a;
        Ui.Toast(bad.Offline ? Wsm.NoService : bad.Error ?? "The settings were not saved.", InfoBarSeverity.Error);
        return false;
    }

    public static string PolicyLabel(string p) => p switch { "auto" => "Update automatically", "off" => "Don't check", _ => "Ask before updating" };
    public static string SourceLabel(string s) =>
        s.StartsWith("cask:") ? "Homebrew" : s.StartsWith("mas:") ? "App Store" : s.StartsWith("sparkle:") ? "the developer's update feed"
        : s.StartsWith("url:") ? "a download link" : s.StartsWith("builtin:") ? "macOS" : "";
}
