// MacApps (src/wsm-manager-winui/MacApps.cs): what the Running page and General's "WSM tools in macOS" row show,
// from the JSON wsmd sends.
using System.Text.Json.Nodes;
using WsmManager;

namespace WsmManager
{
    // The real Wsm (Wsm.cs) needs WinUI; MacApps only reads this (LifeView.Waiting in the app).
    public static class Wsm { public const string Waiting = "Starting WSM…"; }
}

static class Tests
{
    static int failures, checks;
    static void Check(bool ok, string what, [System.Runtime.CompilerServices.CallerLineNumber] int line = 0)
    {
        checks++;
        if (!ok) { failures++; Console.Error.WriteLine($"FAIL line {line}: {what}"); }
    }
    static void Eq<T>(T got, T want, [System.Runtime.CompilerServices.CallerLineNumber] int line = 0) =>
        Check(EqualityComparer<T>.Default.Equals(got, want), $"got <{got}>, want <{want}>", line);
    static JsonNode J(string s) => JsonNode.Parse(s)!;

    static int Main()
    {
        // ---- running apps (GET /api/mac/apps)
        var apps = J("""
            {"known":true,"updated_ms":5,"apps":[
             {"bundle":"com.apple.Safari","name":"Safari","policy":"regular","hidden":false,"active":true,"mac_windows":2,"windows_on_host":1,"badge":"","can_quit":true},
             {"bundle":"com.apple.mail","name":"Mail","policy":"regular","hidden":true,"active":false,"mac_windows":3,"windows_on_host":0,"badge":"12","can_quit":true},
             {"bundle":"com.example.menu","name":"","policy":"accessory","hidden":false,"mac_windows":0,"windows_on_host":0,"can_quit":true},
             {"bundle":"com.apple.finder","name":"Finder","policy":"regular","mac_windows":0,"can_quit":false},
             {"bundle":"com.apple.notes","name":"Notes","policy":"regular","mac_windows":1},
             {"bundle":"com.apple.helper","name":"Helper","policy":"prohibited"},
             {"bundle":"com.apple.helper2","name":"Helper 2","policy":"prohibited"},
             null, 7]}
            """);
        Check(MacApps.Supported(apps) && MacApps.Known(apps), "known");
        Eq(MacApps.Shown(apps).Count, 5);
        Eq(MacApps.Helpers(apps).Count, 2);
        Eq(MacApps.Count(apps), 5);
        Eq(MacApps.Note(apps, false), "");
        var shown = MacApps.Shown(apps);
        Eq(MacApps.Where(shown[0]), "1 window on Windows");
        Eq(MacApps.Where(shown[1]), "3 windows on the Mac");
        Eq(MacApps.Where(shown[2]), "In the Mac menu bar");
        Eq(MacApps.Where(shown[3]), "No windows open");
        Eq(MacApps.Where(shown[4]), "1 window on the Mac");
        Eq(MacApps.Where(J("""{"policy":"regular"}""")), "");
        Eq(MacApps.Name(shown[2]), "com.example.menu");   // no name: the bundle id
        Eq(MacApps.Name(J("{}")), "");
        Check(MacApps.CanHide(shown[0]) && !MacApps.CanHide(shown[1]) && !MacApps.CanHide(shown[2]), "hide: regular and not hidden only");
        Check(MacApps.CanQuit(shown[0]) && !MacApps.CanQuit(shown[3]) && !MacApps.CanQuit(shown[4]), "quit: can_quit true only");

        var waiting = J("""{"known":false,"apps":[{"bundle":"a.b","name":"A","policy":"regular"}]}""");
        Eq(MacApps.Count(waiting), 0);
        Check(MacApps.Note(waiting, false).StartsWith("macOS isn't running"), "not known yet");
        Eq(MacApps.Note(J("""{"known":true,"apps":[]}"""), false), "No apps are open on the Mac.");
        Eq(MacApps.Note(J("""{"apps":[]}"""), false), "Not available in this version of WSM.");
        Eq(MacApps.Note(null, false), "Not available in this version of WSM.");
        Eq(MacApps.Note(null, true), Wsm.Waiting);
        Eq(MacApps.Count(J("""{"known":"yes","apps":"x"}""")), 0);   // wrong types never throw
        Eq(MacApps.Shown(J("""{"known":true,"apps":"x"}""")).Count, 0);

        Eq(MacApps.ActionError("mac not connected", "Mail"), "macOS isn't running.");
        Eq(MacApps.ActionError("not running", "Mail"), "Mail isn't running any more.");
        Eq(MacApps.ActionError("protected", "Finder"), "WSM doesn't quit Finder: macOS needs it.");
        Eq(MacApps.ActionError(null, "Mail"), "That didn't work. Try again in a moment.");
        Eq(MacApps.Plural(1, "window", "windows"), "1 window");
        Eq(MacApps.Plural(0, "window", "windows"), "0 windows");

        // ---- companion log (GET /api/companion/log)
        Eq(MacApps.Ago(-1), "never");
        Eq(MacApps.Ago(double.NaN), "never");
        Eq(MacApps.Ago(4000), "just now");
        Eq(MacApps.Ago(42_000), "42 s ago");
        Eq(MacApps.Ago(3 * 60_000), "3 min ago");
        Eq(MacApps.Ago(5 * 3_600_000), "5 h ago");
        var log = J("""
            {"now_ms":100000,"log":[
             {"at":10000,"kind":"app","outcome":"allowed"},
             {"at":98000,"kind":"url","outcome":"not allowed"},
             {"at":99000,"kind":"weird"}]}
            """);
        Eq(MacApps.LogUnavailable(log, false), null);
        var rows = MacApps.Log(log);
        Eq(rows.Count, 3);
        Eq(rows[0], ("just now", "Request", "Refused: unknown", false));             // newest first
        Eq(rows[1], ("just now", "Open a link", "Refused: not allowed", false));
        Eq(rows[2], ("2 min ago", "Open a Windows app", "Done", true));
        Eq(MacApps.Log(log, 1).Count, 1);
        var noNow = MacApps.Log(J("""{"log":[{"at":1,"kind":"folder","outcome":"allowed"}]}"""));
        Eq(noNow[0], ("", "Open a folder", "Done", true));
        var many = new JsonArray();
        for (int i = 0; i < 20; i++) many.Add(new JsonObject { ["at"] = i, ["kind"] = "file", ["outcome"] = "allowed" });
        Eq(MacApps.Log(new JsonObject { ["now_ms"] = 20, ["log"] = many }).Count, 8);
        Eq(MacApps.LogUnavailable(J("""{"ok":false,"error":"companion off"}"""), false), "WSM Companion is turned off on this PC.");
        Eq(MacApps.LogUnavailable(J("{}"), false), "Not available in this version of WSM.");
        Eq(MacApps.LogUnavailable(null, true), Wsm.Waiting);

        // ---- WSM tools in macOS (GET /api/guest/status)
        string Date(long ms) => $"<{ms}>";
        Eq(MacApps.Guest(J("""{"ok":false}"""), Date), null);
        var fresh = MacApps.Guest(J("""
            {"host_version":"1.4.0","bundle":null,"guest":{"reachable":false,"installed":false},"action":"unknown","reason":"not checked yet","last":null,"busy":false,"checked_ms":0}
            """), Date)!;
        Eq(fresh.Note, "Not checked yet.");
        Check(fresh.CheckEnabled && !fresh.ShowUpdate && !fresh.ShowReinstall && !fresh.Poll && fresh.Version == "", "fresh");
        var current = MacApps.Guest(J("""
            {"host_version":"1.4.0","bundle":{"version":"7","min_host_version":"1.2"},"guest":{"installed":true,"version":"7"},"action":"none","reason":"","last":null,"busy":false,"checked_ms":1700000000000}
            """), Date)!;
        Eq(current.Note, "Up to date. Checked <1700000000000>.");
        Eq(current.Version, "7");
        Check(current.ShowReinstall && !current.ShowUpdate && current.CheckText == "Check now", "up to date");
        var update = MacApps.Guest(J("""
            {"host_version":"1","bundle":{"version":"8"},"guest":{"installed":true,"version":"7"},"action":"install","busy":false,"last":{"ran":true,"exit_code":3,"message":"disk full"}}
            """), Date)!;
        Eq(update.Note, "Version 8 is ready to install. The last install didn't finish: disk full.");
        Check(update.ShowUpdate && update.UpdateText == "Update" && !update.ShowReinstall, "update");
        var install = MacApps.Guest(J("""{"host_version":"1","guest":{"installed":false},"action":"install","last":{"ran":true,"exit_code":2,"message":""}}"""), Date)!;
        Eq(install.Note, "Not installed in macOS yet. The last install didn't finish: error 2.");
        Eq(install.UpdateText, "Install");
        var busy = MacApps.Guest(J("""{"host_version":"1","guest":{"installed":true,"version":"7"},"action":"install","busy":true,"last":{"ran":true,"exit_code":1}}"""), Date)!;
        Eq(busy.Note, "Working in macOS. Installing can take a few minutes.");
        Check(!busy.CheckEnabled && busy.CheckText == "Working" && !busy.ShowUpdate && !busy.ShowReinstall && busy.Poll, "busy");
        Eq(MacApps.Guest(J("""{"host_version":"1","action":"guest_unreachable"}"""), Date)!.Note, "macOS isn't running. WSM checks when it starts.");
        Eq(MacApps.Guest(J("""{"host_version":"1","bundle":{"min_host_version":"2.0"},"action":"host_too_old"}"""), Date)!.Note, "These tools need WSM 2.0 or later.");
        Eq(MacApps.Guest(J("""{"host_version":"1","action":"no_bundle"}"""), Date)!.Note, "This copy of WSM has no macOS tools to install.");
        Eq(MacApps.Guest(J("""{"host_version":"1","action":"unknown","reason":"index.json: bad"}"""), Date)!.Note, "index.json: bad");
        Eq(MacApps.Guest(J("""{"host_version":"1","action":"none","guest":{"installed":true,"version":"7"},"last":{"ran":true,"exit_code":0}}"""), Date)!.Note, "Up to date.");
        Eq(MacApps.GuestJobError(new ApiResult { Status = 409, Json = J("""{"ok":false,"error":"busy"}""") }), "WSM is already working on it.");
        Eq(MacApps.GuestJobError(new ApiResult { Offline = true }), "That didn't start. Try again in a moment.");

        // ---- AI agents (GET /api/agent/settings, /api/agent/activity)
        var ag = Agents.Settings(J("""
            {"ok":true,"mcp_command":"claude mcp add wsm -- \"C:\\WSM\\wsm.exe\" mcp","terminal":"stale","terminal_off":false,
             "permissions":[{"key":"mcp","title":"Agents can use the Mac","detail":"x","on":true},{"key":"run","title":"Run commands","detail":"y","on":false},5,{"title":"no key"}]}
            """))!;
        Eq(ag.McpCommand, "claude mcp add wsm -- \"C:\\WSM\\wsm.exe\" mcp");
        Check(ag.TerminalInstalled && ag.TerminalStale, "stale counts as installed");
        Eq(ag.Permissions.Count, 2);
        Check(ag.Permissions[0].On && ag.Permissions[0].Enabled && !ag.Permissions[1].On && ag.Permissions[1].Enabled, "switches");
        var off = Agents.Settings(J("""{"ok":true,"permissions":[{"key":"mcp","on":false},{"key":"run","on":true}]}"""))!;
        Check(off.Permissions[0].Enabled && !off.Permissions[1].Enabled && !off.TerminalInstalled, "master off greys the rest");
        Check(Agents.Settings(J("""{"ok":false}""")) == null && Agents.Settings(null) == null, "no agent support");
        Eq(Agents.Toggle("power", true).ToJsonString(), "{\"power\":true}");
        var acts = Agents.Activity(J("""
            {"ok":true,"items":[{"t":1000,"via":"mcp","tool":"mac_run","summary":"make test","ok":true,"ms":2500,"client":"claude-code"},
                                {"t":61000,"via":"cli","tool":"exec","summary":"","ok":false,"ms":10,"client":""},"junk"]}
            """), 121000);
        Eq(acts.Count, 2);
        Eq(acts[0].Title, "make test");
        Eq(acts[0].Detail, "Agent (claude-code) · mac_run · 2 min ago · 2.5 s");
        Check(acts[0].Ok && !acts[1].Ok, "ok flags");
        Eq(acts[1].Title, "exec");
        Eq(acts[1].Detail, "Command line · exec · 1 min ago");
        Eq(Agents.TerminalDone("remove"), "Removed from Windows Terminal.");
        Eq(Agents.ActivityNote(0), "Nothing yet. Agents' actions show up here.");
        Eq(Agents.ActivityNote(1), "The last 1 action, newest first. Typed text is never recorded.");

        // ---- Mac > Settings (MacSettings.cs, GET/POST /api/guest/settings)
        var ms = MacSettings.Parse(J("""
            {"ok":true,"settings":[
             {"id":"notifications","kind":"toggle","title":"Mac notifications on Windows","detail":"d1","value":"on","choices":[]},
             {"id":"notify-content","kind":"choice","title":"What notifications show","detail":"","value":"title","choices":["full","title","none",7]},
             {"id":"links","kind":"toggle","title":"Open links on Windows","detail":"","value":"unavailable","choices":[]},
             {"id":"apps","kind":"toggle","title":"","detail":"","value":"off","choices":[]},
             {"id":"x","kind":"slider","title":"?","value":"on"},
             {"id":"empty","kind":"choice","title":"?","value":"a","choices":[]},
             {"kind":"toggle","value":"on"}],
             "actions":[{"id":"doctor","title":"Check WSM","detail":"d"},{"title":"no id"}]}
            """))!;
        Eq(ms.Settings.Count, 4);                                        // unknown kind, choice without choices, no id: dropped
        Check(ms.Settings[0].On && !ms.Settings[0].IsChoice && ms.Settings[0].Available, "toggle on");
        Eq(string.Join(",", ms.Settings[1].Choices), "full,title,none"); // a number is not a choice
        Check(!ms.Settings[2].Available, "unavailable");
        Eq(ms.Settings[3].Title, "apps");                                // no title: the id
        Eq(ms.Actions.Count, 1);
        Check(MacSettings.Parse(J("""{"ok":false,"error":"macOS is not running"}""")) == null && MacSettings.Parse(null) == null, "no list");
        Eq(MacSettings.Change("links", "on").ToJsonString(), "{\"id\":\"links\",\"value\":\"on\"}");
        Eq(MacSettings.Run("doctor").ToJsonString(), "{\"action\":\"doctor\"}");
        Eq(MacSettings.ChoiceTitle("notify-content", "none"), "Only the app's name");
        Eq(MacSettings.ChoiceTitle("other", "fast-mode"), "Fast mode");
        Eq(MacSettings.Done(ms.Settings[1], "full"), "What notifications show: Title and text.");
        Eq(MacSettings.Done(ms.Settings[0], "off"), "Mac notifications on Windows: off.");
        Check(MacSettings.Confirm("companion", "off") != null && MacSettings.Confirm("companion", "on") == null && MacSettings.Confirm("links", "off") == null, "confirm only turning off Companion/apps");
        Eq(MacSettings.Report("  \r\n"), "Done.");
        Eq(MacSettings.Report("ok a\r\nwarn b\n"), "ok a\nwarn b");
        Check(MacSettings.Report(new string('x', 5000)).Length < 4100, "report capped");
        Eq(MacSettings.StatusOf(new ApiResult { Status = 200, Json = J("""{"ok":true}""") }, ms, "x").Badge, "1 on");
        Eq(MacSettings.StatusOf(new ApiResult { Offline = true }, null, "no service").Note, "no service");
        Eq(MacSettings.StatusOf(new ApiResult { Status = 409, Json = J("""{"ok":false,"error":"macOS is not running"}""") }, null, "x").Badge, "Mac is off");
        Eq(MacSettings.StatusOf(new ApiResult { Status = 409, Json = J("""{"ok":false,"error":"WSM's tools are not installed on the Mac yet"}""") }, null, "x").Badge, "Not on the Mac yet");
        Eq(MacSettings.StatusOf(new ApiResult { Status = 404 }, null, "x").Badge, "Not in this version");
        var bad = MacSettings.StatusOf(new ApiResult { Status = 500, Json = J("""{"ok":false,"error":"the Mac's answer is not JSON"}""") }, null, "x");
        Check(bad.Tone == "bad" && bad.Note == "the Mac's answer is not JSON", "other errors shown as they are");

        Lifecycle();

        Console.WriteLine($"winui unit tests: {checks} checks, {failures} failures");
        return failures == 0 ? 0 : 1;
    }

    // ---- the lifecycle model (src/wsm-manager-winui/Lifecycle.cs): a fake wsmd launcher and a fake clock
    sealed class FakeLauncher : IServiceLauncher
    {
        public bool Running;                // a wsmd process exists
        public int Launches, Stops;
        public Func<LaunchResult> Next = () => LaunchResult.Ok;
        public bool StaysUp;                // a launched wsmd keeps running (but whether it answers is the test's choice)
        public bool IsRunning() => Running;
        public LaunchResult Launch() { Launches++; var r = Next(); if (r.Started && StaysUp) Running = true; return r; }
        public void Stop() { Stops++; Running = false; }
    }
    static readonly DateTime T0 = new(2026, 1, 1, 12, 0, 0, DateTimeKind.Utc);
    static DateTime At(double s) => T0.AddSeconds(s);

    static void Lifecycle()
    {
        // Up from the first poll: nothing is launched, no banner.
        var f = new FakeLauncher();
        var sv = new ServiceSupervisor(f);
        Eq(sv.Phase, ServicePhase.Checking);
        Check(sv.Observe(Reach.Up, At(0)), "first answer is a change");
        Eq(sv.Phase, ServicePhase.Up); Eq(f.Launches, 0);
        Check(!sv.Observe(Reach.Up, At(1)), "same answer, no change");
        var mac = new MacMachine();
        Check(LifeView.BannerFor(sv, mac) == null, "no banner while up");

        // Busy (connected, no answer in time: wsmd is in a long request) is alive: never launch a second wsmd.
        f = new FakeLauncher(); sv = new ServiceSupervisor(f);
        for (int i = 0; i < 20; ++i) sv.Observe(Reach.Busy, At(i * 10));
        Eq(sv.Phase, ServicePhase.Up); Eq(f.Launches, 0);
        Eq(LifeView.Waiting(sv), "WSM is busy with another request. Try again in a moment.");

        // Refused with no wsmd: start it at once, then back off 2, 4, 8, 16 s; 5 tries, then Failed with why.
        f = new FakeLauncher(); sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Refused, At(0));
        Eq(sv.Phase, ServicePhase.Starting); Eq(f.Launches, 1); Eq(sv.Attempts, 1);
        Eq(LifeView.ChipFor(sv, mac).Text, "Starting WSM");
        Check(LifeView.BannerFor(sv, mac) is { Error: false, Progress: true, Title: "Starting WSM…" }, "calm starting banner with progress");
        sv.Observe(Reach.Refused, At(1));
        Eq(f.Launches, 1);                                   // waiting out the 2 s backoff
        sv.Observe(Reach.Refused, At(2));
        Eq(f.Launches, 2);
        sv.Observe(Reach.Refused, At(5)); Eq(f.Launches, 2); // next at 2 + 4 = 6
        sv.Observe(Reach.Refused, At(6)); Eq(f.Launches, 3);
        sv.Observe(Reach.Refused, At(14)); Eq(f.Launches, 4);
        sv.Observe(Reach.Refused, At(29)); Eq(f.Launches, 4);
        sv.Observe(Reach.Refused, At(30)); Eq(f.Launches, 5); Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(45)); Eq(f.Launches, 5); Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(46));
        Eq(sv.Phase, ServicePhase.Failed); Eq(f.Launches, 5);
        Eq(sv.Error, "WSM's background service stopped right after starting (5 tries).");
        var b = LifeView.BannerFor(sv, mac);
        Check(b is { Error: true, Action: "Restart service", SecondAction: "Open logs" }, "failed: one real action and the logs");
        Check(b!.Message == sv.Error && !b.Message!.Contains("reopen"), "says what failed, never close and reopen");
        Eq(LifeView.ChipFor(sv, mac).Tone, "bad");
        sv.Observe(Reach.Refused, At(200)); Eq(f.Launches, 5);   // failed stays failed: no more tries until Restart
        Eq(LifeView.Waiting(sv), "WSM's background service didn't start.");

        // A later answer still recovers (started by the launcher's watchdog, say).
        Check(sv.Observe(Reach.Up, At(210)), "recovers");
        Eq(sv.Phase, ServicePhase.Up); Eq(sv.Attempts, 0); Check(sv.Error == null, "error cleared");

        // Restart service: stops a running (hung) wsmd, forgets the tries, starts at the next poll.
        f = new FakeLauncher { Running = true }; sv = new ServiceSupervisor(f, hangLimit: TimeSpan.FromSeconds(45));
        sv.Observe(Reach.Refused, At(0));
        Eq(sv.Phase, ServicePhase.Starting); Eq(f.Launches, 0);          // a wsmd exists: wait for it, don't start another
        sv.Observe(Reach.Refused, At(44)); Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(45));
        Eq(sv.Phase, ServicePhase.Failed); Eq(sv.Error, "WSM's background service is running but doesn't answer.");
        sv.Restart(At(50));
        Eq(f.Stops, 1); Eq(sv.Phase, ServicePhase.Starting); Eq(sv.Attempts, 0);
        sv.Observe(Reach.Refused, At(50)); Eq(f.Launches, 1);
        sv.Observe(Reach.Up, At(52)); Eq(sv.Phase, ServicePhase.Up);

        // A launched wsmd that is starting (process exists, port not bound yet) is waited for, not launched again.
        f = new FakeLauncher { StaysUp = true }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Refused, At(0)); Eq(f.Launches, 1);
        sv.Observe(Reach.Refused, At(3)); sv.Observe(Reach.Refused, At(10)); Eq(f.Launches, 1);
        sv.Observe(Reach.Up, At(11)); Eq(sv.Phase, ServicePhase.Up);

        // wsmd.exe missing: no retries, fail at once with the launcher's words.
        f = new FakeLauncher { Next = () => new LaunchResult(false, "wsmd.exe isn't in C:\\WSM\\bin.", Permanent: true) }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Refused, At(0));
        Eq(sv.Phase, ServicePhase.Failed); Eq(f.Launches, 1); Eq(sv.Error, "wsmd.exe isn't in C:\\WSM\\bin.");
        // A launch error that may pass: retried, and the last error is what the banner says.
        f = new FakeLauncher { Next = () => new LaunchResult(false, "Access is denied.") }; sv = new ServiceSupervisor(f, backoff: new[] { TimeSpan.FromSeconds(1) });
        sv.Observe(Reach.Refused, At(0)); sv.Observe(Reach.Refused, At(1)); sv.Observe(Reach.Refused, At(2));
        Eq(f.Launches, 2); Eq(sv.Phase, ServicePhase.Failed); Eq(sv.Error, "Access is denied.");

        // Never up yet and checking: the chip says Connecting, no banner (the first poll decides).
        sv = new ServiceSupervisor(new FakeLauncher());
        Eq(LifeView.ChipFor(sv, mac).Text, "Connecting"); Check(LifeView.BannerFor(sv, mac) == null, "no banner while checking");

        // ---- macOS: one state machine from /api/vm/status
        JsonNode Vm(string state, bool guest = false) => J($$"""{"state":"{{state}}","qmp_reachable":true,"guest_connected":{{(guest ? "true" : "false")}}}""");
        sv = new ServiceSupervisor(new FakeLauncher()); sv.Observe(Reach.Up, At(0));
        mac = new MacMachine();
        mac.Observe(Vm("stopped"), false, At(0));
        Eq(mac.Phase, MacPhase.Off); Eq(LifeView.ChipFor(sv, mac).Text, "Mac off");
        Check(LifeView.BannerFor(sv, mac) == null, "Mac off: no banner, the chip and tiles say it");
        Eq(LifeView.OpeningNote(mac), "Starting macOS…");
        // Start: the chip moves at once, before wsmd's state does.
        mac.Request(MacRequest.Start, At(1));
        Eq(mac.Phase, MacPhase.Starting); Eq(mac.Step, 1);
        mac.Observe(Vm("stopped"), false, At(3)); Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("starting"), false, At(4)); Eq(mac.Stage, "Starting the virtual machine"); Eq(mac.Step, 1);
        mac.Observe(Vm("waiting_for_guest"), false, At(20)); Eq(mac.Stage, "Booting macOS"); Eq(mac.Step, 2);
        Eq(LifeView.ChipFor(sv, mac).Tip, "Booting macOS (step 2 of 3)");
        mac.Observe(Vm("waiting_for_guest", guest: true), false, At(40)); Eq(mac.Stage, "Connecting to macOS"); Eq(mac.Step, 3);
        mac.Observe(Vm("ready", guest: true), false, At(45));
        Eq(mac.Phase, MacPhase.Ready); Eq(mac.Pending, MacRequest.None); Eq(LifeView.ChipFor(sv, mac).Text, "Mac ready");
        Eq(LifeView.OpeningNote(mac), "Opening");
        // A start that wsmd never acts on stops pretending after the grace period.
        mac = new MacMachine(); mac.Observe(Vm("stopped"), false, At(0));
        mac.Request(MacRequest.Start, At(0));
        mac.Observe(Vm("stopped"), false, At(89)); Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("stopped"), false, At(91)); Eq(mac.Phase, MacPhase.NeedsAttention); Eq(mac.Detail, "macOS didn't start.");
        // wsmd answers the start with an error: Needs attention with its words, and a Restart macOS action.
        mac = new MacMachine(); mac.Observe(Vm("stopped"), false, At(0));
        mac.Request(MacRequest.Start, At(0));
        mac.RequestFailed("QEMU exited: not enough memory", At(2));
        Eq(mac.Phase, MacPhase.NeedsAttention); Eq(mac.Detail, "QEMU exited: not enough memory");
        Check(LifeView.BannerFor(sv, mac) is { Error: true, Action: "Restart macOS", Message: "QEMU exited: not enough memory" }, "Mac failure banner");
        mac.Observe(Vm("starting"), false, At(10)); Eq(mac.Phase, MacPhase.Starting);   // a later start clears it
        // Sleep and wake, shut down.
        mac = new MacMachine(); mac.Observe(Vm("ready"), false, At(0));
        mac.Request(MacRequest.Sleep, At(1)); Eq(mac.Phase, MacPhase.Sleeping);
        mac.Observe(Vm("paused"), false, At(2)); Eq(mac.Phase, MacPhase.Sleeping); Eq(mac.Pending, MacRequest.None);
        Eq(LifeView.OpeningNote(mac), "Waking macOS…"); Eq(LifeView.ChipFor(sv, mac).Text, "Mac sleeping");
        mac.Request(MacRequest.Stop, At(3)); Eq(mac.Phase, MacPhase.ShuttingDown);
        mac.Observe(Vm("paused"), false, At(5)); Eq(mac.Phase, MacPhase.ShuttingDown);
        mac.Observe(Vm("stopping"), false, At(8)); Eq(mac.Phase, MacPhase.ShuttingDown);
        mac.Observe(Vm("stopped"), false, At(20)); Eq(mac.Phase, MacPhase.Off); Eq(mac.Pending, MacRequest.None);
        // Restart: shutting down, then starting, then ready.
        mac = new MacMachine(); mac.Observe(Vm("ready"), false, At(0));
        mac.Request(MacRequest.Restart, At(1)); Eq(mac.Phase, MacPhase.ShuttingDown);
        mac.Observe(Vm("stopping"), false, At(3)); Eq(mac.Phase, MacPhase.ShuttingDown);
        mac.Observe(Vm("stopped"), false, At(10)); Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("starting"), false, At(12)); Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("ready"), false, At(60)); Eq(mac.Phase, MacPhase.Ready); Eq(mac.Pending, MacRequest.None);
        // The rest of wsmd's states, and the installer.
        Eq(MacMachine.Map("setup_attention", true, false, false).Phase, MacPhase.NeedsAttention);
        Eq(MacMachine.Map("crashed", false, false, false).Detail, "macOS stopped unexpectedly.");
        Eq(MacMachine.Map("not_installed", false, false, false).Phase, MacPhase.NotInstalled);
        Eq(MacMachine.Map("starting", true, false, true).Stage, "Installing macOS");
        Eq(MacMachine.Map("something_new", false, false, false).Phase, MacPhase.Unknown);
        // While wsmd itself is starting, the chip is about WSM, whatever macOS was last.
        var down = new ServiceSupervisor(new FakeLauncher()); down.Observe(Reach.Refused, At(0));
        mac = new MacMachine(); mac.Observe(Vm("ready"), false, At(0));
        Eq(LifeView.ChipFor(down, mac).Text, "Starting WSM");
        Eq(LifeView.WaitingBadge(down), ("Starting WSM", "busy"));
        // ApiResult: why a request went unanswered.
        Eq(new ApiResult { Offline = true, Refused = true }.Reach, Reach.Refused);
        Eq(new ApiResult { Offline = true }.Reach, Reach.Busy);
        Eq(new ApiResult { Status = 200 }.Reach, Reach.Up);
    }
}
