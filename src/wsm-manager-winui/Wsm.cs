using System.Text.Json;
using System.Text.Json.Nodes;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager;

public enum Tone { Ready, Busy, Idle, Bad }
public sealed record RuntimeCopy(Tone Tone, string Label, string Text);

// Shared state, polled by MainWindow every 2.5 s (runtime), 5 s (host) and 10 s (apps). Pages listen to Changed.
public static class Wsm
{
    public static string Runtime = "unknown";
    public static JsonNode? Vm, Setup, Host;
    public static List<JsonNode> Apps = new();
    public static HashSet<string> Running = new();
    public static readonly List<double> MemHistory = new();
    public const int MaxSamples = 90;
    public static event Action? Changed;
    public static event Action? AppsChanged;

    public static readonly string[] Awake = { "ready", "waiting_for_guest", "setup_attention", "booting", "starting" };
    public static bool IsAwake => Awake.Contains(Runtime);
    public static bool Blocked => Runtime is "unreachable" or "not_installed";
    public const string NoService = "WSM's background service isn't responding. Close and reopen WSM.";

    static readonly Dictionary<string, RuntimeCopy> Copy = new()
    {
        ["ready"] = new(Tone.Ready, "Running", "Ready"),
        ["waiting_for_guest"] = new(Tone.Busy, "Starting", "Starting. Apps can open once macOS is up."),
        ["setup_attention"] = new(Tone.Bad, "Needs attention", "macOS setup needs attention. Save a diagnostic report in Settings."),
        ["booting"] = new(Tone.Busy, "Starting", "Starting. Apps can open once macOS is up."),
        ["starting"] = new(Tone.Busy, "Starting", "Starting. Apps can open once macOS is up."),
        ["stopping"] = new(Tone.Busy, "Stopping", "Stopping macOS."),
        ["paused"] = new(Tone.Idle, "Resting", "Resting. Apps open in a few seconds."),
        ["stopped"] = new(Tone.Idle, "Shut down", "Shut down. Opening an app starts it."),
        ["crashed"] = new(Tone.Bad, "Stopped", "The runtime stopped unexpectedly."),
        ["not_installed"] = new(Tone.Bad, "Not installed", "The macOS runtime isn't installed yet."),
        ["unreachable"] = new(Tone.Bad, "No connection", "Can't reach WSM's background service."),
    };
    public static RuntimeCopy Status
    {
        get
        {
            var s = Copy.TryGetValue(Runtime, out var c) ? c : new RuntimeCopy(Tone.Idle, "Checking", "Checking the runtime");
            if (Setup.B("running"))
                s = s with { Tone = Tone.Busy, Text = Setup.S("state") == "downloading" ? "Downloading macOS." : $"Installing the runtime, {Math.Round(Setup.D("percent"))}%." };
            if (Runtime == "ready" && Running.Count > 0)
                s = s with { Text = $"Ready. {Running.Count} {(Running.Count == 1 ? "app" : "apps")} open." };
            return s;
        }
    }
    public static string StateLabel => Copy.TryGetValue(Runtime, out var c) ? c.Label : "Checking";

    public static async Task RefreshRuntimeAsync()
    {
        var vmT = Api.Get("/api/vm/status"); var setupT = Api.Get("/api/provision/status"); var winsT = Api.Get("/api/windows");
        var vm = await vmT; var setup = await setupT; var wins = await winsT;
        if (vm.Offline || vm.Json == null) { Runtime = "unreachable"; Vm = null; }
        else
        {
            Runtime = setup.Json.Bn("vm_exists") == false ? "not_installed" : vm.Json.S("state") ?? "unknown";
            Vm = vm.Json; Setup = setup.Json;
            Running = wins.Json.Items().Select(w => w.S("title") ?? "").Where(t => t.Length > 0).ToHashSet();
        }
        var used = Vm.D("working_set_mb");
        if (used > 0) { MemHistory.Add(used); if (MemHistory.Count > MaxSamples) MemHistory.RemoveAt(0); }
        Changed?.Invoke();
    }
    public static async Task RefreshAppsAsync()
    {
        var r = await Api.Get("/api/apps");
        if (r.Json is JsonArray a) { Apps = a.Items().ToList(); AppsChanged?.Invoke(); }   // keep the last list while unreachable
    }
    public static async Task RefreshHostAsync()
    {
        var r = await Api.Get("/api/system");
        if (!r.Offline && r.Json is JsonObject && r.Json.Bn("ok") != false) { Host = r.Json; Changed?.Invoke(); }
    }
    public static void NotifyChanged() => Changed?.Invoke();

    public static async Task ToggleSleepAsync()
    {
        var r = await Api.Post(IsAwake ? "/api/vm/sleep" : "/api/vm/start", "", Api.Slow);
        if (r.Offline) Ui.Toast(NoService, InfoBarSeverity.Error);
        await RefreshRuntimeAsync();
    }
    public static async Task ShutDownAsync()
    {
        if (!await Ui.Confirm("Shut down macOS?", "Open Mac apps will close. Opening an app starts macOS again.", "Shut down")) return;
        var r = await Api.Post("/api/vm/stop", "", Api.Slow);
        if (!r.Ok) Ui.Toast(r.Error ?? "Couldn't shut down the runtime.", InfoBarSeverity.Error);
        await RefreshRuntimeAsync();
    }
    // Stop, then start: used after changes that apply at the next start.
    public static async Task RestartAsync(string toast)
    {
        var s = await Api.Post("/api/vm/stop", "", Api.Slow);
        if (s.Ok) _ = Api.Post("/api/vm/start", "", Api.Slow);
        else Ui.Toast(s.Error ?? "Couldn't restart macOS.", InfoBarSeverity.Error);
        await RefreshRuntimeAsync();
        if (s.Ok) Ui.Toast(toast);
    }
}

// Where WSM keeps its files; same order as wsm::core::resolve_wsm_root (src/wsm-core/include/wsm/paths.hpp).
public static class WsmRoot
{
    public static readonly string Path = Resolve();
    static string Resolve()
    {
        var env = Environment.GetEnvironmentVariable("WSM_ROOT");
        if (!string.IsNullOrEmpty(env)) return env;
        var local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        try
        {
            var cfg = System.IO.Path.Combine(local, "WSM", "root.txt");
            if (File.Exists(cfg)) { var line = File.ReadLines(cfg).FirstOrDefault()?.Trim(); if (!string.IsNullOrEmpty(line)) return line; }
        }
        catch { }
        // Portable layout: this exe sits in <root>\bin\winui\ or deeper in a build folder. The root holds
        // src\wsm-guest (installed and in the source tree); "ui" is the web Manager folder of installs before 0.3.
        var d = new DirectoryInfo(AppContext.BaseDirectory);
        for (int up = 0; up < 8 && d != null; ++up, d = d.Parent)
            if (Directory.Exists(System.IO.Path.Combine(d.FullName, "src", "wsm-guest")) || Directory.Exists(System.IO.Path.Combine(d.FullName, "ui"))) return d.FullName;
        return System.IO.Path.Combine(local, "WSM");
    }
    public static bool RuntimeReady => File.Exists(System.IO.Path.Combine(Path, "runtime", "config", "runtime-ready.json"));
}

// The Manager's own choices (the web Manager kept these in localStorage): %LOCALAPPDATA%\WSM\manager-winui.json.
public static class Store
{
    static readonly string File_ = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WSM", "manager-winui.json");
    static JsonObject data = Load();
    static JsonObject Load()
    {
        try { return JsonNode.Parse(File.ReadAllText(File_)) as JsonObject ?? new(); } catch { return new(); }
    }
    public static JsonNode? Get(string key) => data.N(key);
    public static void Set(string key, JsonNode? value)
    {
        data[key] = value?.DeepClone();
        try { Directory.CreateDirectory(Path.GetDirectoryName(File_)!); File.WriteAllText(File_, data.ToJsonString(new JsonSerializerOptions { WriteIndented = true })); } catch { }
    }
}
