// MacApps (src/wsm-manager-winui/MacApps.cs): what the Running page and General's "WSM tools in macOS" row show,
// from the JSON wsmd sends.
using System.Text.Json.Nodes;
using WsmManager;

namespace WsmManager
{
    // The real Wsm (Wsm.cs) needs WinUI; MacApps only reads this.
    public static class Wsm { public const string NoService = "WSM's background service isn't responding. Close and reopen WSM."; }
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
        Eq(MacApps.Note(null, true), Wsm.NoService);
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
        Eq(MacApps.LogUnavailable(null, true), Wsm.NoService);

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

        // ---- Memory (Mac > Memory, /api/settings/memory and /api/vm/status adaptive_memory)
        var mset = Memory.ParseSettings(J("""{"ok":true,"adaptive":true,"limit_mib":0,"release":"auto","state":{}}"""))!;
        Check(mset.Adaptive && mset.LimitMib == 0 && mset.Release == "auto" && mset.OffReason == "", "memory settings");
        Check(Memory.ParseSettings(J("""{"ok":false,"error":"x"}""")) == null, "no settings from an error");
        var working = Memory.ParseLive(J("""
            {"bus_open":true,"bus":{"problem":""},"reported":true,"stale":false,"active":true,"total_mib":16384,"used_mib":3072,
             "allowance_mib":4096,"balloon_mib":12288,"headroom_mib":1024,"reason":"idle","qemu_ws_mib":4300,
             "release":"trim-reset","started_release":"trim-reset"}
            """));
        Eq(working.BalloonMib, 12288); Eq(working.QemuWsMib, 4300); Eq(working.Effective, "trim-reset");
        var st0 = Memory.StatusOf(mset, working, "ready", false, "no service");
        Eq(st0.Badge, "Working"); Eq(st0.Tone, "good");
        Check(st0.Line.Contains("macOS uses 3.0 GB, may use 4.0 GB; 12.0 GB given back"), st0.Line);
        Eq(Memory.StatusOf(mset, working, "ready", true, "no service").Line, "no service");
        Eq(Memory.StatusOf(null, working, "ready", false, "x").Badge, "Not in this version");
        Eq(Memory.StatusOf(mset with { Adaptive = false }, working, "ready", false, "x").Badge, "Off");
        var offWhy = Memory.StatusOf(mset with { Release = "off", OffReason = "The WSM bus did not open in 5 minutes" }, working, "ready", false, "x");
        Check(offWhy.Badge == "Off" && offWhy.Tone == "bad" && offWhy.Line.StartsWith("Off because the WSM bus did not open in 5 minutes. Choose Auto"), offWhy.Line);
        Eq(Memory.StatusOf(mset, Memory.Live.None, "stopped", false, "x").Badge, "Mac is off");
        Eq(Memory.StatusOf(mset, working with { Started = "off" }, "ready", false, "x").Badge, "Waiting for restart");
        var notConn = Memory.StatusOf(mset, Memory.Live.None with { BusProblem = "QEMU runs in Windows session 1" }, "ready", false, "x");
        Check(notConn.Badge == "Not connected" && notConn.Line.EndsWith("QEMU runs in Windows session 1."), notConn.Line);
        Eq(Memory.StatusOf(mset, Memory.Live.None, "starting", false, "x").Badge, "Waiting for macOS");
        Eq(Memory.StatusOf(mset, working with { Reported = false }, "ready", false, "x").Badge, "Waiting for macOS");
        Eq(Memory.StatusOf(mset, working with { Active = false, Reason = "safety: pressure stayed critical" }, "ready", false, "x").Badge, "Gave it all back");
        Eq(Memory.StatusOf(mset, working with { Active = false, Reason = "disabled" }, "ready", false, "x").Badge, "Not steering");
        Eq(Memory.StatusOf(mset with { Release = "off" }, working with { Effective = "off", Started = "off" }, "ready", false, "x").Badge, "Partly on");
        Eq(Memory.StatusOf(mset, working with { Stale = true }, "ready", false, "x").Badge, "Not updating");
        // the release list: Auto, Trim, Off (and trim-reset when it is the setting)
        Eq(string.Join(",", Memory.ReleaseChoices("auto")), "auto,trim,off");
        Eq(string.Join(",", Memory.ReleaseChoices("trim-reset")), "auto,trim,trim-reset,off");
        Eq(Memory.ReleaseTitle("trim-reset"), "Trim and reset");
        // the ceiling slider: right end = no limit, 512 MB steps, never under 2 GB
        Eq(Memory.SliderMax(16384), 16384); Eq(Memory.SliderMax(10000), 9728); Eq(Memory.SliderMax(0), 2560);
        Eq(Memory.LimitToSlider(0, 16384), 16384); Eq(Memory.LimitToSlider(1024, 16384), 2048); Eq(Memory.LimitToSlider(8192, 16384), 8192);
        Eq(Memory.SliderToLimit(16384, 16384), 0); Eq(Memory.SliderToLimit(8000, 16384), 8192); Eq(Memory.SliderToLimit(100, 16384), 2048);
        Eq(Memory.LimitText(0), "No limit"); Eq(Memory.LimitText(6144), "At most 6.0 GB");
        Eq(Api.Text(Memory.Limit(6144)), "{\"limit_mib\":6144}"); Eq(Api.Text(Memory.Release("auto")), "{\"release\":\"auto\"}");
        Eq(Api.Text(Memory.Adaptive(false)), "{\"adaptive\":false}");
        Check(Memory.NeedsRestart(J("""{"ok":true,"note":"release applies at the next start of macOS"}""")), "restart note");
        Check(!Memory.NeedsRestart(J("""{"ok":true}""")), "no restart note");
        // Check now: the release check in words
        var chk = Memory.CheckOf(J("""{"bus_open":true,"verify":{"verdict":"returned","given_mib":7066,"baseline_age_s":120,"qemu_ws_drop_mib":4500,"ratio_pct":64,"qemu_ws_mib":4000,"pc_avail_gain_mib":4400}}"""));
        Check(chk.Title == "Windows got the memory back" && chk.Tone == "good" && chk.Text.Contains("fell by 4.4 GB (64%)"), chk.Text);
        Eq(Memory.CheckOf(J("""{"bus_open":true,"verify":{"verdict":"kept"}}""")).Tone, "bad");
        Eq(Memory.CheckOf(J("""{"bus_open":false}""")).Title, "Nothing to check");
        Eq(Memory.CheckOf(J("""{"bus_open":true}""")).Title, "No check yet");
        Eq(Memory.AdvancedTitle("memory-shrink", "fast"), "Fast (2 GB a step)");
        // the history: 10 minutes, one sample per refresh, none without a report; points right-aligned to now
        var hist = new Memory.History();
        hist.Add(0, Memory.Live.None);
        Eq(hist.Samples.Count, 0);
        for (int t = 0; t <= 700; t += 5) hist.Add(t, working);
        hist.Add(700, working);
        Check(hist.Samples.Count == 121 && hist.Samples[0].T == 100, $"kept {hist.Samples.Count} from {hist.Samples[0].T}");
        Eq(hist.Max, 4300);
        var line = hist.Line(s => s.Used, 600, 100, 700, 4096);
        Check(line.Count == 121 && Math.Abs(line[^1].X - 600) < 1e-9 && Math.Abs(line[0].X) < 1e-9, "x from 0 to w");
        Check(Math.Abs(line[^1].Y - (100 - 1 - 98 * 0.75)) < 1e-9, "y scaled to top");
        Eq(hist.Line(s => s.Used, 0, 100, 700, 4096).Count, 0);
        Eq(new Memory.History().Max, 0);

        Console.WriteLine($"winui unit tests: {checks} checks, {failures} failures");
        return failures == 0 ? 0 : 1;
    }
}
