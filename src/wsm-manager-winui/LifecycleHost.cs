using System.Diagnostics;
using System.Text.Json.Nodes;
namespace WsmManager;

// The app's one copy of the lifecycle model (Lifecycle.cs): MainWindow polls, everything else reads Chip/Banner or
// calls the actions here. Runs on the UI thread (DispatcherTimer polls and button handlers).
public static class Lifecycle
{
    public static ServiceSupervisor Service { get; private set; } = new(new WsmdLauncher());
    public static MacMachine Mac { get; private set; } = new();
    public static event Action? Changed;
    public static event Action? Recovered;        // wsmd answers again after it was down: pages reload

    public static Chip Chip => LifeView.ChipFor(Service, Mac);
    public static Banner? Banner => LifeView.BannerFor(Service, Mac);
    public static bool ServiceUp => Service.IsUp;
    // Poll every second while something is moving, every 2.5 s otherwise.
    public static bool Fast => !Service.IsUp || Mac.Phase is MacPhase.Starting or MacPhase.ShuttingDown || Mac.Pending != MacRequest.None;

    public static Action? Poll;                   // MainWindow: poll wsmd now (any thread)
    static DateTime lastNudge;
    static bool downSeen;                         // a poll found wsmd not answering since it last answered
    static readonly object gate = new();
    static readonly List<TaskCompletionSource<bool>> serviceWaiters = new();
    static readonly List<TaskCompletionSource<bool>> macWaiters = new();

    public static void Init()
    {
        // A request from any page went unanswered: check on wsmd now instead of at the next tick.
        Api.Offline += _ => Nudge();
        // An action (install, launch, save) sent while WSM is still starting waits for it instead of failing.
        Api.BeforeAction = () => WhenServiceUpAsync(TimeSpan.FromSeconds(60));
    }

    public static void Nudge()
    {
        var now = DateTime.UtcNow;
        if (now - lastNudge < TimeSpan.FromSeconds(1)) return;
        lastNudge = now;
        Poll?.Invoke();
    }

    // Wsm.RefreshRuntimeAsync's answers: GET /api/vm/status and /api/provision/status.
    public static void Observe(ApiResult vm, JsonNode? setup)
    {
        var now = DateTime.UtcNow;
        if (pinned != null) { ApplyPin(now); Settle(); Changed?.Invoke(); return; }
        Service.Observe(vm.Reach, now);
        if (Service.IsUp && vm.Json != null) Mac.Observe(vm.Json, setup.B("running"), now);
        else if (!Service.IsUp) Mac.Observe(null, false, now);
        var recovered = Service.IsUp && downSeen;
        downSeen = !Service.IsUp;
        Settle();
        Changed?.Invoke();
        if (recovered) Recovered?.Invoke();
    }

    static void Settle()
    {
        lock (gate)
        {
            if (Service.IsUp || Service.Phase == ServicePhase.Failed)
            {
                foreach (var w in serviceWaiters) w.TrySetResult(Service.IsUp);
                serviceWaiters.Clear();
            }
            if (Mac.Phase is MacPhase.Ready or MacPhase.NeedsAttention or MacPhase.NotInstalled || Service.Phase == ServicePhase.Failed)
            {
                foreach (var w in macWaiters) w.TrySetResult(Mac.Phase == MacPhase.Ready && Service.IsUp);
                macWaiters.Clear();
            }
        }
    }

    static async Task<bool> Wait(List<TaskCompletionSource<bool>> list, Func<bool?> now, TimeSpan timeout)
    {
        TaskCompletionSource<bool> tcs;
        lock (gate)
        {
            if (now() is bool done) return done;
            tcs = new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
            list.Add(tcs);
        }
        // Keep polling while waiting (the setup wizard has no poll timer of its own).
        var deadline = DateTime.UtcNow + timeout;
        while (!tcs.Task.IsCompleted && DateTime.UtcNow < deadline)
        {
            Nudge();
            await Task.WhenAny(tcs.Task, Task.Delay(1000));
        }
        lock (gate) list.Remove(tcs);
        return tcs.Task.IsCompletedSuccessfully && tcs.Task.Result;
    }

    // True once wsmd answers; false if it failed to start or the timeout passed. Never shows anything itself:
    // the chip and the banner already say "Starting WSM…".
    public static Task<bool> WhenServiceUpAsync(TimeSpan timeout) =>
        Wait(serviceWaiters, () => Service.IsUp ? true : Service.Phase == ServicePhase.Failed ? false : null, timeout);

    // Opening an app or the Mac desktop while macOS is off or asleep: start it and wait until it is ready.
    public static async Task<bool> EnsureMacReadyAsync(TimeSpan? timeout = null)
    {
        if (!await WhenServiceUpAsync(TimeSpan.FromSeconds(60))) return false;
        if (Mac.Phase == MacPhase.Ready) return true;
        if (Mac.Phase == MacPhase.NotInstalled) return false;
        if (Mac.Phase != MacPhase.Starting) _ = StartMacAsync();     // off, asleep, or needs attention: start it
        return await Wait(macWaiters, () => Mac.Phase == MacPhase.Ready ? true : null, timeout ?? TimeSpan.FromMinutes(5));
    }

    // Something that starts macOS by itself (POST /api/apps/launch) was sent: show "Starting macOS" at once.
    public static void NoteStarting()
    {
        if (Mac.Phase is MacPhase.Off or MacPhase.Sleeping or MacPhase.Unknown) { Mac.Request(MacRequest.Start, DateTime.UtcNow); Changed?.Invoke(); }
    }

    public static async Task StartMacAsync()
    {
        Mac.Request(MacRequest.Start, DateTime.UtcNow);
        Changed?.Invoke(); Nudge();
        var r = await Api.Post("/api/vm/start", "", Api.Slow);
        if (!r.Offline && !r.Ok) Mac.RequestFailed(r.Error ?? "macOS didn't start.", DateTime.UtcNow);
        Settle(); Changed?.Invoke(); Poll?.Invoke();
    }

    public static async Task SleepMacAsync()
    {
        Mac.Request(MacRequest.Sleep, DateTime.UtcNow);
        Changed?.Invoke();
        var r = await Api.Post("/api/vm/sleep", "", Api.Slow);
        if (!r.Offline && !r.Ok) { Mac.Request(MacRequest.None, DateTime.UtcNow); Ui.Toast(r.Error ?? "macOS didn't go to sleep.", Microsoft.UI.Xaml.Controls.InfoBarSeverity.Error); }
        Changed?.Invoke(); Poll?.Invoke();
    }

    public static async Task StopMacAsync(bool confirm = true)
    {
        if (confirm && !await Ui.Confirm("Shut down macOS?", "Open Mac apps will close. Opening an app starts macOS again.", "Shut down")) return;
        Mac.Request(MacRequest.Stop, DateTime.UtcNow);
        Changed?.Invoke();
        var r = await Api.Post("/api/vm/stop", "", Api.Slow);
        if (!r.Offline && !r.Ok) { Mac.Request(MacRequest.None, DateTime.UtcNow); Ui.Toast(r.Error ?? "macOS didn't shut down.", Microsoft.UI.Xaml.Controls.InfoBarSeverity.Error); }
        Changed?.Invoke(); Poll?.Invoke();
    }

    // Stop, then start. Also used after changes that apply at the next start.
    public static async Task<bool> RestartMacAsync()
    {
        Mac.Request(MacRequest.Restart, DateTime.UtcNow);
        Changed?.Invoke();
        var s = await Api.Post("/api/vm/stop", "", Api.Slow);
        if (!s.Offline && !s.Ok)
        {
            // A Mac that never started (needs attention, crashed) has nothing to stop: start it anyway.
            if (Mac.RawState is not ("stopped" or "crashed" or "setup_attention")) { Mac.RequestFailed(s.Error ?? "macOS didn't restart.", DateTime.UtcNow); Changed?.Invoke(); return false; }
        }
        var r = await Api.Post("/api/vm/start", "", Api.Slow);
        if (!r.Offline && !r.Ok) { Mac.RequestFailed(r.Error ?? "macOS didn't start.", DateTime.UtcNow); Settle(); Changed?.Invoke(); return false; }
        Changed?.Invoke(); Poll?.Invoke();
        return true;
    }

    // The banner's "Restart service": end a wsmd that doesn't answer and start a fresh one.
    public static void RestartService()
    {
        Service.Restart(DateTime.UtcNow);
        Changed?.Invoke();
        lastNudge = DateTime.MinValue; Nudge();
    }

    public static void OpenLogs()
    {
        var dir = Path.Combine(WsmRoot.Path, "logs");
        try
        {
            Directory.CreateDirectory(dir);
            Process.Start(new ProcessStartInfo("explorer.exe", $"\"{dir}\"") { UseShellExecute = true });
        }
        catch (Exception e) { Ui.Toast($"Couldn't open {dir}: {e.Message}", Microsoft.UI.Xaml.Controls.InfoBarSeverity.Error); }
    }

    // --state <name> (scripts/smoke-winui.ps1): show one lifecycle state for a screenshot, whatever wsmd answers, and
    // never start wsmd. service-down, service-starting, mac-off, mac-starting, ready, mac-attention.
    public static readonly string[] States = { "service-down", "service-starting", "mac-off", "mac-starting", "ready", "mac-attention" };
    static string? pinned;
    public static void Pin(string state) { if (!States.Contains(state)) return; pinned = state; ApplyPin(DateTime.UtcNow); }
    static void ApplyPin(DateTime now)
    {
        LaunchResult launch = pinned == "service-down"
            ? new(false, @"wsmd.exe isn't in C:\Program Files\WSM\bin. Run the WSM installer again and choose Repair.", Permanent: true)
            : LaunchResult.Ok;
        Service = new ServiceSupervisor(new PinnedLauncher(launch));
        Mac = new MacMachine();
        if (pinned is "service-down" or "service-starting") { Service.Observe(Reach.Refused, now); return; }
        Service.Observe(Reach.Up, now);
        var state = pinned switch { "mac-starting" => "waiting_for_guest", "ready" => "ready", "mac-attention" => "stopped", _ => "stopped" };
        Mac.Observe(new JsonObject { ["state"] = state, ["qmp_reachable"] = true, ["guest_connected"] = false }, false, now);
        if (pinned == "mac-attention") { Mac.Request(MacRequest.Start, now); Mac.RequestFailed("QEMU stopped while starting macOS. See wsm-default-qemu.log.", now); }
    }
    sealed class PinnedLauncher(LaunchResult result) : IServiceLauncher
    {
        public bool IsRunning() => false;
        public LaunchResult Launch() => result;
        public void Stop() { }
    }
}

// Starts wsmd.exe the way WsmManager.exe does: hidden, from its own folder, with the same WSM root.
sealed class WsmdLauncher : IServiceLauncher
{
    // Installed and built layouts: <bin>\wsmd.exe with this app in <bin>\winui\.
    public static string? Find()
    {
        var baseDir = AppContext.BaseDirectory.TrimEnd('\\', '/');
        string?[] candidates =
        {
            Path.Combine(Path.GetDirectoryName(baseDir) ?? baseDir, "wsmd.exe"),
            Path.Combine(baseDir, "wsmd.exe"),
            Path.Combine(WsmRoot.Path, "bin", "wsmd.exe"),
            Path.Combine(WsmRoot.Path, "build", "native", "bin", "wsmd.exe"),
        };
        return candidates.FirstOrDefault(File.Exists);
    }

    public bool IsRunning()
    {
        try
        {
            var ps = Process.GetProcessesByName("wsmd");
            foreach (var p in ps) p.Dispose();
            return ps.Length > 0;
        }
        catch { return false; }
    }

    public LaunchResult Launch()
    {
        if (Environment.GetEnvironmentVariable("WSM_NO_SERVICE_AUTOSTART") == "1")
            return new(false, "Starting WSM's background service is turned off here (WSM_NO_SERVICE_AUTOSTART=1).", Permanent: true);
        var exe = Find();
        if (exe == null)
            return new(false, $"wsmd.exe isn't in {Path.GetDirectoryName(AppContext.BaseDirectory.TrimEnd('\\', '/'))}. Run the WSM installer again and choose Repair.", Permanent: true);
        try
        {
            var psi = new ProcessStartInfo(exe) { UseShellExecute = false, CreateNoWindow = true, WorkingDirectory = Path.GetDirectoryName(exe)! };
            psi.Environment["WSM_ROOT"] = WsmRoot.Path;
            using var p = Process.Start(psi);
            return p == null ? new(false, $"Windows didn't start {exe}.") : LaunchResult.Ok;
        }
        catch (Exception e) { return new(false, $"Windows didn't start {exe}: {e.Message}"); }
    }

    public void Stop()
    {
        try
        {
            foreach (var p in Process.GetProcessesByName("wsmd"))
                using (p) { try { p.Kill(); p.WaitForExit(3000); } catch { } }
        }
        catch { }
    }
}
