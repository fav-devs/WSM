using System.Text.Json.Nodes;
namespace WsmManager;

// The Manager owns WSM: it keeps the background service (wsmd) running and shows the Mac as one state machine.
// This file has no WinUI in it, so tests/manager-winui/unit runs it with a fake service and a fake clock.
//   ServiceSupervisor: is wsmd answering? Slow is not down: while a wsmd.exe process exists, an unanswered poll is
//                      Busy (macOS under load) and the last known state stays. Only when the process is gone is it
//                      started again, with backoff, and only after MaxAttempts (about a minute) does it say why.
//   MacMachine:        Off, Starting (with its stage), Ready, Sleeping, Shutting down, Needs attention, from
//                      GET /api/vm/status plus what the user just asked for, so the chip moves at once.
//   LifeView:          the one status chip and the one banner every page shares (pages never report connectivity).

// One poll of wsmd. Refused: nothing accepted the connection. Busy: no answer in time. Neither says wsmd is gone:
// under load (Xcode starting, host CPU at 100 %) a live wsmd missed its answers for 20-35 s at a time, and a full
// accept queue refuses connections. ServiceSupervisor asks whether the wsmd.exe process exists to tell them apart.
public enum Reach { Up, Refused, Busy }

// Busy: wsmd runs but is slow to answer; the Manager keeps the last known state and says so quietly.
public enum ServicePhase { Checking, Up, Busy, Starting, Failed }

public sealed record LaunchResult(bool Started, string? Error = null, bool Permanent = false)
{
    public static readonly LaunchResult Ok = new(true);
}

// Starts and stops wsmd.exe. WsmdLauncher (LifecycleHost.cs) is the real one; the unit tests use a fake.
public interface IServiceLauncher
{
    bool IsRunning();                 // a wsmd process exists (it may still be starting, or hung)
    LaunchResult Launch();
    void Stop();                      // ends a wsmd that runs but never answers
}

public sealed class ServiceSupervisor
{
    // Waits after attempt 1, 2, ... before the next one. MaxAttempts = Backoff.Length + 1: about a minute of failed
    // starts (with the process gone each time) before the Manager reports an error.
    public static readonly TimeSpan[] DefaultBackoff = { TimeSpan.FromSeconds(2), TimeSpan.FromSeconds(4), TimeSpan.FromSeconds(8), TimeSpan.FromSeconds(16), TimeSpan.FromSeconds(30) };
    // A wsmd we started gets this long to answer before it counts as busy instead of starting.
    public static readonly TimeSpan DefaultStartLimit = TimeSpan.FromSeconds(60);
    // Busy this long without one answer: the banner offers Restart service (still not an error: it runs).
    public static readonly TimeSpan DefaultLongBusy = TimeSpan.FromSeconds(120);

    readonly IServiceLauncher launcher;
    readonly TimeSpan[] backoff;
    readonly TimeSpan startLimit, longBusy;
    DateTime nextAttempt = DateTime.MinValue;
    DateTime? unansweredSince;                    // the first unanswered poll since the last answer
    DateTime? launchedAt;                         // our last launch, until wsmd answers
    string? lastLaunchError;

    public ServiceSupervisor(IServiceLauncher launcher, TimeSpan[]? backoff = null, TimeSpan? startLimit = null, TimeSpan? longBusy = null)
    {
        this.launcher = launcher;
        this.backoff = backoff ?? DefaultBackoff;
        this.startLimit = startLimit ?? DefaultStartLimit;
        this.longBusy = longBusy ?? DefaultLongBusy;
    }

    public ServicePhase Phase { get; private set; } = ServicePhase.Checking;
    public int Attempts { get; private set; }
    public int MaxAttempts => backoff.Length + 1;
    public string? Error { get; private set; }    // set only while Failed: what went wrong, in a sentence
    public bool EverUp { get; private set; }
    public bool IsUp => Phase == ServicePhase.Up;
    // Connected, perhaps slowly: wsmd runs. Pages keep what they show and actions are sent (wsmd queues them).
    public bool IsAlive => Phase is ServicePhase.Up or ServicePhase.Busy;
    public bool LongBusy { get; private set; }
    public TimeSpan Unanswered(DateTime now) => unansweredSince is { } t ? now - t : TimeSpan.Zero;

    // One poll's answer. Returns true when Phase, Attempts, Error or LongBusy changed.
    public bool Observe(Reach reach, DateTime now)
    {
        var before = (Phase, Attempts, Error, LongBusy);
        if (reach == Reach.Up)
        {
            Phase = ServicePhase.Up; EverUp = true; LongBusy = false;
            Attempts = 0; Error = null; unansweredSince = null; launchedAt = null; nextAttempt = DateTime.MinValue; lastLaunchError = null;
        }
        else Unanswered_(now);
        return before != (Phase, Attempts, Error, LongBusy);
    }

    void Unanswered_(DateTime now)
    {
        unansweredSince ??= now;
        if (launcher.IsRunning())
        {
            // It runs. Just started by us: Starting, for a while. Otherwise slow: Busy, never a second wsmd and
            // never an error, whatever the reason (load, a long request, a full accept queue).
            if (Phase == ServicePhase.Failed) return;          // a wsmd from elsewhere (the launcher's watchdog): wait for its answer
            Phase = launchedAt is { } t && now - t < startLimit ? ServicePhase.Starting : ServicePhase.Busy;
            LongBusy = Phase == ServicePhase.Busy && now - unansweredSince.Value >= longBusy;
            return;
        }
        // The process is gone: start it again.
        LongBusy = false;
        if (Phase == ServicePhase.Failed) return;              // stays failed until Restart(); a later answer still recovers
        Phase = ServicePhase.Starting;
        if (now < nextAttempt) return;
        if (Attempts >= MaxAttempts)
        {
            Fail(lastLaunchError ?? $"WSM's background service stopped right after starting ({Attempts} tries).");
            return;
        }
        var r = launcher.Launch();
        Attempts++;
        launchedAt = now;
        lastLaunchError = r.Started ? null : r.Error;
        if (!r.Started && r.Permanent) { Fail(r.Error ?? "WSM's background service couldn't be started."); return; }
        nextAttempt = now + backoff[Math.Min(Attempts - 1, backoff.Length - 1)];
    }

    void Fail(string why) { Phase = ServicePhase.Failed; Error = why; }

    // "Restart service": end a wsmd that doesn't answer, forget the failed tries, and start again at the next poll.
    public void Restart(DateTime now)
    {
        if (launcher.IsRunning()) launcher.Stop();
        Attempts = 0; Error = null; unansweredSince = null; launchedAt = null; lastLaunchError = null; LongBusy = false;
        nextAttempt = now;
        Phase = ServicePhase.Starting;
    }
}

public enum MacPhase { Unknown, NotInstalled, Off, Starting, Ready, Sleeping, ShuttingDown, NeedsAttention }
public enum MacRequest { None, Start, Stop, Sleep, Restart }

public sealed class MacMachine
{
    // How long a request may go unanswered by wsmd's state before the chip stops pretending.
    public static readonly TimeSpan StartGrace = TimeSpan.FromSeconds(90), StopGrace = TimeSpan.FromSeconds(120), SleepGrace = TimeSpan.FromSeconds(20);
    public const int Steps = 3;

    MacRequest want;
    DateTime wantAt;
    string? failure;                                  // the last start/stop error from wsmd, until the next request

    public MacPhase Phase { get; private set; } = MacPhase.Unknown;
    public string? Stage { get; private set; }        // while Starting: what macOS is doing
    public int Step { get; private set; }             // while Starting: 1..Steps
    public string? Detail { get; private set; }       // while NeedsAttention: why
    public string RawState { get; private set; } = "unknown";
    public MacRequest Pending => want;

    // The user asked for something: show it at once; wsmd's state catches up within a poll or two.
    public void Request(MacRequest r, DateTime now)
    {
        want = r; wantAt = now; failure = null;
        Apply(now);
    }
    // wsmd answered the request with an error (POST /api/vm/start: {"ok":false,"error":...}).
    public void RequestFailed(string? error, DateTime now)
    {
        failure = string.IsNullOrWhiteSpace(error) ? "macOS didn't start." : error;
        want = MacRequest.None;
        Apply(now);
    }

    // wsmd's view: GET /api/vm/status (null when the service isn't answering). setupRunning: the installer owns it.
    public void Observe(JsonNode? vm, bool setupRunning, DateTime now)
    {
        // A request's grace period doesn't run while wsmd didn't answer (busy): only fresh answers count against it.
        if (vm != null && lastSeen is { } seen && now - seen > PollGap && want != MacRequest.None) wantAt += now - seen - PollGap;
        if (vm != null) lastSeen = now;
        RawState = vm == null ? "unknown" : vm.S("state") ?? "unknown";
        qmp = vm.B("qmp_reachable"); guest = vm.B("guest_connected"); setup = setupRunning;
        lastError = vm.S("last_error");
        Apply(now);
    }
    bool qmp, guest, setup;
    string? lastError;
    DateTime? lastSeen;
    static readonly TimeSpan PollGap = TimeSpan.FromSeconds(3);

    void Apply(DateTime now)
    {
        var (phase, stage, step, detail) = Map(RawState, qmp, guest, setup);
        var age = now - wantAt;
        switch (want)
        {
            case MacRequest.Start:
                if (phase is MacPhase.Ready) want = MacRequest.None;
                else if (phase is MacPhase.Off or MacPhase.Sleeping or MacPhase.Unknown)
                {
                    if (age < StartGrace) (phase, stage, step, detail) = (MacPhase.Starting, "Starting the virtual machine", 1, null);
                    else { want = MacRequest.None; failure = "macOS didn't start."; }   // stays until it starts or is ready
                }
                break;
            case MacRequest.Stop:
                if (phase is MacPhase.Off or MacPhase.NotInstalled) want = MacRequest.None;
                else if (age < StopGrace && phase is not MacPhase.NeedsAttention) (phase, stage, step, detail) = (MacPhase.ShuttingDown, null, 0, null);
                else want = MacRequest.None;
                break;
            case MacRequest.Restart:
                // Shutting down until it is off, then starting: the caller sends start once stop returns.
                if (phase is MacPhase.Ready && age > TimeSpan.FromSeconds(5)) want = MacRequest.None;
                else if (phase is MacPhase.Off or MacPhase.Unknown) { if (age < StopGrace + StartGrace) (phase, stage, step, detail) = (MacPhase.Starting, "Starting the virtual machine", 1, null); else want = MacRequest.None; }
                else if (phase is MacPhase.Ready or MacPhase.Sleeping) (phase, stage, step, detail) = (MacPhase.ShuttingDown, null, 0, null);
                break;
            case MacRequest.Sleep:
                if (phase is MacPhase.Sleeping or MacPhase.Off) want = MacRequest.None;
                else if (phase is MacPhase.Ready && age < SleepGrace) (phase, stage, step, detail) = (MacPhase.Sleeping, null, 0, null);
                else want = MacRequest.None;
                break;
        }
        if (failure != null)
        {
            if (phase is MacPhase.Ready or MacPhase.Starting) failure = null;
            else (phase, stage, step, detail) = (MacPhase.NeedsAttention, null, 0, failure);
        }
        Phase = phase; Stage = stage; Step = step; Detail = detail;
    }

    // wsmd's runtime states (rt_state_name in src/wsm-runtime/src/runtime_host.cpp, refined in wsmd's /api/vm/status).
    public static (MacPhase Phase, string? Stage, int Step, string? Detail) Map(string state, bool qmp, bool guest, bool setupRunning)
    {
        if (setupRunning && state is "starting" or "waiting_for_guest" or "ready") return (MacPhase.Starting, "Installing macOS", 1, null);
        return state switch
        {
            "ready" => (MacPhase.Ready, null, 0, null),
            "starting" => (MacPhase.Starting, "Starting the virtual machine", 1, null),
            "booting" => (MacPhase.Starting, "Booting macOS", 2, null),
            "waiting_for_guest" => guest ? (MacPhase.Starting, "Connecting to macOS", 3, null) : (MacPhase.Starting, "Booting macOS", 2, null),
            "setup_attention" => (MacPhase.NeedsAttention, null, 0, "macOS setup needs attention."),
            "paused" => (MacPhase.Sleeping, null, 0, null),
            "stopping" => (MacPhase.ShuttingDown, null, 0, null),
            "stopped" => (MacPhase.Off, null, 0, null),
            "crashed" => (MacPhase.NeedsAttention, null, 0, "macOS stopped unexpectedly."),
            "not_installed" => (MacPhase.NotInstalled, null, 0, null),
            _ => (MacPhase.Unknown, null, 0, null),
        };
    }
}

// What the shared chrome shows. Tones are the Badge tones (Visuals.cs): good, busy, bad, neutral, accent.
public sealed record Chip(string Text, string Tone, string Glyph, bool Spinning, string Tip);
public sealed record Banner(bool Error, string Title, string? Message, bool Progress, string? Action, string? SecondAction);

public static class LifeView
{
    public static Chip ChipFor(ServiceSupervisor s, MacMachine m) => s.Phase switch
    {
        ServicePhase.Checking => new("Connecting", "neutral", "\uE895", true, "Connecting to WSM"),
        ServicePhase.Starting => new("Starting WSM", "busy", "\uE895", true, "Starting WSM's background service"),
        ServicePhase.Failed => new("WSM didn't start", "bad", "\uE783", false, s.Error ?? "WSM's background service didn't start."),
        // Slow, not down: the last known Mac state stays everywhere else; the chip only says it is catching up.
        ServicePhase.Busy => new("Mac is busy…", "neutral", "\uE916", true,
            $"macOS is working hard and WSM is slow to answer. Last known: {MacText(m)}."),
        _ => m.Phase switch
        {
            MacPhase.Off => new("Mac off", "neutral", "\uE7E8", false, "macOS is off. Opening an app starts it."),
            MacPhase.Starting => new("Starting macOS", "busy", "\uE895", true, $"{m.Stage ?? "Starting"} (step {Math.Max(1, m.Step)} of {MacMachine.Steps})"),
            MacPhase.Ready => new("Mac ready", "good", "\uE73E", false, "macOS is running."),
            MacPhase.Sleeping => new("Mac sleeping", "neutral", "\uE708", false, "macOS is paused. Apps open in seconds."),
            MacPhase.ShuttingDown => new("Shutting down", "busy", "\uE895", true, "macOS is shutting down."),
            MacPhase.NeedsAttention => new("Needs attention", "bad", "\uE7BA", false, m.Detail ?? "macOS needs attention."),
            MacPhase.NotInstalled => new("Not installed", "bad", "\uE7BA", false, "macOS isn't installed yet."),
            _ => new("Checking", "neutral", "\uE895", true, "Checking macOS"),
        },
    };

    static string MacText(MacMachine m) => m.Phase switch
    {
        MacPhase.Off => "Mac off", MacPhase.Starting => m.Stage ?? "starting macOS", MacPhase.Ready => "Mac ready",
        MacPhase.Sleeping => "Mac sleeping", MacPhase.ShuttingDown => "shutting down", MacPhase.NeedsAttention => "needs attention",
        _ => "not known yet",
    };

    // At most one banner, and only when there is something to know or do. A Mac that is off or starting has none:
    // the chip and the app tiles say so.
    // authProblem: wsmd refused the Manager's access token (Lifecycle.AuthProblem); nothing works until that's fixed.
    public static Banner? BannerFor(ServiceSupervisor s, MacMachine m, string? authProblem = null) => s.Phase switch
    {
        ServicePhase.Up or ServicePhase.Busy when authProblem != null =>
            new(true, "WSM didn't accept the Manager's access token", authProblem + " Restarting the service makes a new one.", false, "Restart service", "Open logs"),
        ServicePhase.Starting when s.EverUp || s.Attempts > 0 => new(false, "Starting WSM…", null, true, null, null),
        ServicePhase.Failed => new(true, "WSM's background service didn't start", s.Error, false, "Restart service", "Open logs"),
        ServicePhase.Busy when s.LongBusy => new(false, "WSM is taking a long time to answer",
            "It is still running; macOS may be under heavy load. Restarting the service doesn't close your Mac apps.", false, "Restart service", "Open logs"),
        ServicePhase.Up when m.Phase == MacPhase.NeedsAttention => new(true, "macOS needs attention", m.Detail, false, "Restart macOS", "Open logs"),
        _ => null,
    };

    // A short line for places that wait on WSM (status texts, empty states): never "close and reopen".
    public static string Waiting(ServiceSupervisor s) => s.Phase switch
    {
        ServicePhase.Failed => "WSM's background service didn't start.",
        ServicePhase.Up or ServicePhase.Busy => "WSM is busy. It catches up in a moment.",
        _ => "Starting WSM…",
    };

    // A page's status badge while its request went unanswered: never "No connection".
    public static (string Text, string Tone) WaitingBadge(ServiceSupervisor s) => s.Phase switch
    {
        ServicePhase.Failed => ("WSM didn't start", "bad"),
        ServicePhase.Up or ServicePhase.Busy => ("Busy", "neutral"),
        _ => ("Starting WSM", "busy"),
    };

    // What an app tile says under its name while it opens.
    public static string OpeningNote(ServiceSupervisor s, MacMachine m) => s.Phase == ServicePhase.Busy ? "Waiting for macOS…" : m.Phase switch
    {
        MacPhase.Off or MacPhase.Starting or MacPhase.Unknown => "Starting macOS…",
        MacPhase.Sleeping => "Waking macOS…",
        _ => "Opening",
    };
}
