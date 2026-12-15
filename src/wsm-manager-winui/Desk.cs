using System.Text.Json.Nodes;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager;

// Mac desktop mode (docs/desktop-mode.md): GET/POST /api/desktop. Fields a POST leaves out are reset to their defaults
// by wsmd, so every POST carries the whole configuration. While the desktop is closed the choices are kept here
// (the web Manager used localStorage) and sent with the next open.
public sealed class DeskConfig
{
    public int? Monitor;
    public string Scale = "fit";
    public bool Borderless = true;
    public string Modifiers = "windows";
    public bool CaptureKeys = true, GuestCursor, MatchResolution;
    public string Filter = "auto";

    public JsonObject Body(string action, bool restartForProfile = false)
    {
        var o = new JsonObject
        {
            ["action"] = action, ["monitor"] = Monitor is int m ? JsonValue.Create(m) : null, ["scale"] = Scale, ["borderless"] = Borderless,
            ["modifiers"] = Modifiers, ["capture_keys"] = CaptureKeys, ["guest_cursor"] = GuestCursor,
            ["match_resolution"] = MatchResolution, ["filter"] = Filter,
        };
        if (restartForProfile) o["restart_for_profile"] = true;
        return o;
    }
    public void Save() => Store.Set("desktop", Body("open"));
    public static DeskConfig Load()
    {
        var c = new DeskConfig(); var j = Store.Get("desktop");
        if (j == null) return c;
        c.Monitor = j.N("monitor") is JsonValue v && v.TryGetValue(out int m) ? m : null;
        c.Scale = j.S("scale") ?? c.Scale; c.Borderless = j.B("borderless", true); c.Modifiers = j.S("modifiers") ?? c.Modifiers;
        c.CaptureKeys = j.B("capture_keys", true); c.GuestCursor = j.B("guest_cursor"); c.MatchResolution = j.B("match_resolution");
        c.Filter = j.S("filter") ?? c.Filter;
        return c;
    }
}

public static class Desk
{
    public static readonly DeskConfig Cfg = DeskConfig.Load();
    public static JsonNode? State;           // last GET /api/desktop (or the state a POST returned)
    public static bool? Available;           // false: this wsmd has no desktop endpoint
    public static bool Active => State.B("active");
    public static event Action? Changed;

    sealed record Answer(JsonNode? State, bool RestartRequired, JsonNode? From, JsonNode? To, bool Restarting, string? Error);

    static async Task<Answer?> Call(JsonObject? body)
    {
        var r = body == null ? await Api.Get("/api/desktop") : await Api.Post("/api/desktop", body, Api.Slow);
        if (r.Offline) return null;                                         // unreachable: keep the last known state
        if (r.Status is 404 or 405 or 501) { Available = false; return null; }
        Available = true;
        var j = r.Json;
        if (j.S("error") == "restart_required") return new(null, true, j.N("from"), j.N("to"), false, null);
        if (j.B("restarting")) return new(null, false, null, null, true, null);
        if (r.Status >= 400 || j.Bn("ok") == false)
            return new(null, false, null, null, false, j.S("error") == "profile_restart_in_progress" ? "macOS is already restarting." : j.S("error") ?? "The Mac desktop couldn't be changed.");
        return new(j.N("state") ?? j, false, null, null, false, null);
    }

    static void Take(JsonNode s)
    {
        State = s;
        if (s.B("active"))
        {
            Cfg.Scale = s.S("scale") ?? Cfg.Scale; Cfg.Borderless = s.B("fullscreen"); Cfg.Modifiers = s.S("modifiers") ?? Cfg.Modifiers;
            if (s.S("filter") is { Length: > 0 } f) Cfg.Filter = f;
        }
        Changed?.Invoke();
    }

    public static async Task RefreshAsync()
    {
        var a = await Call(null);
        if (a?.State != null) Take(a.State); else Changed?.Invoke();
    }

    public static async Task SendAsync(string action, string? okMessage = null)
    {
        var a = await Call(Cfg.Body(action));
        if (a is { RestartRequired: true })
        {
            // Resource profiles: the running macOS is smaller than the Mac desktop profile.
            var ok = await Ui.Confirm("Restart macOS with more resources?", $"Open Mac apps will close. ({Ui.ProfileText(a.From)} → {Ui.ProfileText(a.To)})", "Restart and open");
            if (!ok) { await RefreshAsync(); return; }
            a = await Call(Cfg.Body(action, restartForProfile: true));
        }
        if (a is { Restarting: true }) { Profiles.TrackRestart(); return; }
        if (a == null || a.Error != null)
        {
            Ui.Toast(a?.Error ?? "The Mac desktop couldn't be changed.", InfoBarSeverity.Error);
            await RefreshAsync(); return;
        }
        Take(a.State!);
        if (okMessage != null) Ui.Toast(okMessage);
    }

    public static Task ToggleAsync() => Active ? SendAsync("close") : OpenAsync();

    // Opening the desktop while macOS is off or asleep: start it and wait, with "Starting macOS…" on the button, then
    // open. (With resource profiles on, wsmd starts macOS itself at the desktop's size, so it isn't started here.)
    public static bool StartingMac { get; private set; }
    public static async Task OpenAsync()
    {
        if (Lifecycle.Mac.Phase != MacPhase.Ready && !Profiles.Status.B("enabled"))
        {
            StartingMac = true; Changed?.Invoke();
            try { if (!await Lifecycle.EnsureMacReadyAsync()) return; }
            finally { StartingMac = false; Changed?.Invoke(); }
        }
        await SendAsync("open");
    }

    // A choice: remember it, and apply it now if the desktop is open.
    public static async Task ChooseAsync(Action<DeskConfig> change)
    {
        change(Cfg); Cfg.Save();
        if (Active) await SendAsync("open"); else Changed?.Invoke();
    }
}

// Resource profiles (docs/resource-profiles.md): GET /api/vm/profile; a restart for the Mac desktop profile runs in wsmd
// (clean shutdown, start, wait for ready, open the desktop) and is followed here.
public static class Profiles
{
    public static JsonNode? Status;
    public static string? JobText;           // non-null while a restart for the desktop profile runs
    public static event Action? Changed;
    static bool tracking;
    static readonly Dictionary<string, string> Steps = new()
    {
        ["shutting_down"] = "Shutting macOS down", ["starting"] = "Starting macOS with more resources",
        ["waiting_ready"] = "Waiting for macOS to be ready", ["opening_desktop"] = "Opening the Mac desktop",
    };
    public static readonly Dictionary<string, string> Names = new() { ["lean"] = "Lean", ["desktop"] = "Mac desktop", ["custom"] = "Custom" };

    public static async Task RefreshAsync()
    {
        var r = await Api.Get("/api/vm/profile");
        if (r.Offline) return;
        Status = r.Json.Bn("enabled") == null ? null : r.Json;
        if (Status != null && Steps.ContainsKey(Status.N("transition").S("state") ?? "") && !tracking) TrackRestart();   // started elsewhere (hotkey, CLI)
        Changed?.Invoke();
    }

    public static async void TrackRestart()
    {
        if (tracking) return;
        tracking = true;
        try
        {
            while (true)
            {
                var r = await Api.Get("/api/vm/profile");
                if (r.Offline) { await Task.Delay(2500); continue; }               // wsmd may be busy; keep waiting
                var st = r.Json.N("transition").S("state") ?? "idle";
                if (Steps.TryGetValue(st, out var text)) { JobText = text + "… Open Mac apps are closed."; Changed?.Invoke(); await Task.Delay(2000); continue; }
                JobText = null;
                if (st == "failed") Ui.Toast((r.Json.N("transition").S("error") is { Length: > 0 } e ? e : "macOS couldn't restart.") + " The Mac desktop was not opened.", InfoBarSeverity.Error);
                Status = r.Json; Changed?.Invoke();
                await Desk.RefreshAsync(); await Wsm.RefreshRuntimeAsync();
                break;
            }
        }
        finally { tracking = false; }
    }
}
