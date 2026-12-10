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
    // Only what no click can fix by itself: macOS isn't installed, or WSM's service failed to start (the banner offers
    // the fix). A Mac that is off or a service that is still starting is not blocked: opening something starts it.
    public static bool Blocked => Runtime == "not_installed" || Lifecycle.Service.Phase == ServicePhase.Failed;
    // For status lines that wait on WSM (never "close and reopen"): Starting WSM…, busy, or didn't start.
    public static string Waiting => LifeView.Waiting(Lifecycle.Service);

    // The one status every page shows, from the lifecycle model (LifecycleHost.cs): the header chip's words and tone.
    public static RuntimeCopy Status
    {
        get
        {
            var c = Lifecycle.Chip;
            var tone = c.Tone switch { "good" => Tone.Ready, "busy" => Tone.Busy, "bad" => Tone.Bad, _ => Tone.Idle };
            var s = new RuntimeCopy(tone, c.Text, c.Tip);
            if (Lifecycle.ServiceUp && Setup.B("running"))
                s = s with { Tone = Tone.Busy, Text = Setup.S("state") == "downloading" ? "Downloading macOS." : $"Installing the runtime, {Math.Round(Setup.D("percent"))}%." };
            if (Lifecycle.Mac.Phase == MacPhase.Ready && Running.Count > 0)
                s = s with { Text = $"Ready. {Running.Count} {(Running.Count == 1 ? "app" : "apps")} open." };
            return s;
        }
    }
    public static string StateLabel => Lifecycle.Chip.Text;

    // Polled: the fallback while wsmd's event stream isn't live (MainWindow.PollRuntime).
    public static async Task RefreshRuntimeAsync()
    {
        var vmT = Api.Get("/api/vm/status"); var setupT = Api.Get("/api/provision/status"); var winsT = Api.Get("/api/windows");
        Absorb(await vmT, await setupT, await winsT);
    }

    // Pushed: a "state" event from GET /api/events, {vm, setup, windows} (Events.cs). On the UI thread.
    public static void ApplyState(JsonNode payload)
    {
        static ApiResult Part(JsonNode? n) => n == null ? new ApiResult { Status = 204 } : new ApiResult { Status = 200, Json = n.DeepClone() };
        if (payload.N("vm") is not JsonObject) return;
        Absorb(Part(payload.N("vm")), Part(payload.N("setup")), Part(payload.N("windows")));
    }

    static void Absorb(ApiResult vm, ApiResult setup, ApiResult wins)
    {
        if (vm.Fresh)
        {
            Runtime = setup.Json.Bn("vm_exists") == false ? "not_installed" : vm.Json.S("state") ?? "unknown";
            Vm = vm.Json!;
            if (setup.Fresh) Setup = setup.Json!;
            if (wins.Fresh) Running = wins.Json.Items().Select(w => w.S("title") ?? "").Where(t => t.Length > 0).ToHashSet();
        }
        var vmNode = vm.Fresh ? vm.Json : null;
        if (Runtime == "not_installed" && vmNode is JsonObject o) { vmNode = o.DeepClone(); vmNode["state"] = "not_installed"; }
        Lifecycle.Observe(new ApiResult { Status = vm.Status, Json = vmNode ?? (vm.Unauthorized ? vm.Json : null), Offline = vm.Offline, Refused = vm.Refused }, setup.Fresh ? setup.Json : null);
        // Not answering: busy keeps the last known state; only a wsmd that is starting or didn't start shows none.
        if (!vm.Fresh && !Lifecycle.ServiceUp) Runtime = "unreachable";
        var used = Vm.D("working_set_mb");
        // One sample per 2.5 s, however often the state comes (pushed up to once a second): the chart spans ~4 minutes.
        var now = DateTime.UtcNow;
        if (used > 0 && vm.Fresh && now - lastSample >= TimeSpan.FromSeconds(2.4))
        {
            lastSample = now;
            MemHistory.Add(used); if (MemHistory.Count > MaxSamples) MemHistory.RemoveAt(0);
        }
        Changed?.Invoke();
    }
    static DateTime lastSample;

    // The app library survives WSM being down and restarts of the Manager: the last list wsmd gave is kept on disk, so
    // the Apps page shows every app (launchable: opening one starts WSM and macOS) before wsmd first answers.
    static readonly string AppsCache = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WSM", "apps-cache.json");
    public static bool AppsFromCache { get; private set; }
    public static void LoadAppsCache()
    {
        try
        {
            if (Apps.Count == 0 && File.Exists(AppsCache) && JsonNode.Parse(File.ReadAllText(AppsCache)) is JsonArray a)
            { Apps = a.Items().ToList(); AppsFromCache = true; AppsChanged?.Invoke(); }
        }
        catch { }
    }
    public static async Task RefreshAppsAsync()
    {
        var r = await Api.Get("/api/apps");
        if (r.Json is not JsonArray a) return;                       // keep the last list while WSM is starting
        var text = a.ToJsonString();
        var same = !AppsFromCache && text == appsText;
        Apps = a.Items().ToList(); AppsFromCache = false; appsText = text;
        AppsChanged?.Invoke();
        if (!same) try { Directory.CreateDirectory(Path.GetDirectoryName(AppsCache)!); File.WriteAllText(AppsCache, text); } catch { }
    }
    static string appsText = "";
    public static async Task RefreshHostAsync()
    {
        var r = await Api.Get("/api/system");
        if (!r.Offline && r.Json is JsonObject && r.Json.Bn("ok") != false) { Host = r.Json; Changed?.Invoke(); }
    }
    public static void NotifyChanged() => Changed?.Invoke();

    // The runtime panel's and palette's power actions: all go through the lifecycle host, so the chip moves at once.
    public static Task ToggleSleepAsync() =>
        Lifecycle.Mac.Phase is MacPhase.Ready or MacPhase.Starting ? Lifecycle.SleepMacAsync() : Lifecycle.StartMacAsync();
    public static Task ShutDownAsync() => Lifecycle.StopMacAsync();
    // Stop, then start: used after changes that apply at the next start.
    public static async Task RestartAsync(string toast)
    {
        if (await Lifecycle.RestartMacAsync()) Ui.Toast(toast);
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
