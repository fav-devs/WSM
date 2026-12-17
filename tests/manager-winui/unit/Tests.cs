// MacApps (src/wsm-manager-winui/MacApps.cs): what the Running page and General's "WSM tools in macOS" row show,
// from the JSON wsmd sends.
using System.Text.Json.Nodes;
using WsmManager;

namespace WsmManager
{
    // The real Wsm (Wsm.cs) needs WinUI; MacApps only reads this (LifeView.Waiting in the app).
    public static class Wsm { public const string Waiting = "Starting WSM…"; }
}

static partial class Tests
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

        // ---- Mac > Settings > System Integrity Protection (Sip in MacSettings.cs, GET/POST /api/settings/macos)
        var sp = Sip.Parse(J("""{"sip":"off","sip_acknowledged":false,"guest":{"opencore":true,"configured":"on","running":"on","restart_needed":false},"restart_needed":false,"pending":false,"note":""}"""))!;
        Check(!sp.On && !sp.Acknowledged && sp.Value == "off" && sp.OpenCore == true, "sip: new install, off but not chosen");
        Eq(Sip.Line(sp), "Not chosen yet: WSM changes nothing in macOS until you choose. Now: on.");
        sp = Sip.Parse(J("""{"sip":"off","sip_acknowledged":true,"guest":{"running":"on","restart_needed":true},"restart_needed":true}"""))!;
        Eq(Sip.Line(sp), "Now: on. After the next full restart of macOS: off.");
        sp = Sip.Parse(J("""{"sip":"on","sip_acknowledged":true,"guest":null,"pending":true}"""))!;
        Eq(Sip.Line(sp), "Applied when macOS next starts.");
        sp = Sip.Parse(J("""{"sip":"off","sip_acknowledged":true,"guest":{"opencore":false}}"""))!;
        Eq(Sip.Line(sp), "This VM has no OpenCore boot disk, so WSM can't change SIP in it.");
        sp = Sip.Parse(J("""{"sip":"off","sip_acknowledged":true,"guest":{"running":"custom"}}"""))!;
        Eq(Sip.Line(sp), "Now: custom (partly off).");
        Check(Sip.Parse(J("""{"sip":"maybe"}""")) == null && Sip.Parse(J("""{"error":"x"}""")) == null && Sip.Parse(null) == null, "sip: no setting");
        Eq(Sip.Change("on").ToJsonString(), "{\"sip\":\"on\"}");
        Check(Sip.Explainer.Length == 4 && Sip.Explainer[1][0] == "With SIP off:" && Sip.Explainer[2][0] == "What you give up:", "sip: dialog text");

        // ---- Mac > Settings > Visual effects (Glass in MacSettings.cs, "transparency" in GET/POST /api/settings/macos)
        var both = J("""{"sip":"on","sip_acknowledged":true,"guest":null,"note":"SIP is on in macOS.","transparency":{"setting":"full","guest":{"setting":"full","macos":"full","simulators":3,"simulators_reduced":0},"pending":false,"problem":"none","note":""}}""");
        var gl = Glass.Parse(both)!;
        Check(gl.On && gl.Value == "full" && !gl.Pending && gl.Problem == "none" && gl.Guest is { Macos: "full", Simulators: 3, SimulatorsReduced: 0 }, "glass: full, read from macOS");
        Eq(Glass.Line(gl), "Now in macOS: on. Simulator devices with reduced transparency: 0 of 3.");
        Eq(Sip.Parse(both)!.Note, "SIP is on in macOS.");   // the SIP note stays the top-level one
        gl = Glass.Parse(J("""{"sip":"off","transparency":{"setting":"reduced","guest":{"setting":"reduced","macos":"reduced","simulators":0,"simulators_reduced":0},"pending":false,"problem":"none"}}"""))!;
        Check(!gl.On && gl.Value == "reduced", "glass: reduced");
        Eq(Glass.Line(gl), "Now in macOS: transparency reduced.");
        gl = Glass.Parse(J("""{"transparency":{"setting":"full","guest":null,"pending":true,"problem":"not_running","note":""}}"""))!;
        Check(gl.Guest == null && gl.Pending, "glass: macOS off, a change waits");
        Eq(Glass.Line(gl), "Applied when macOS next starts.");
        gl = Glass.Parse(J("""{"transparency":{"setting":"full","guest":{"setting":"reduced","macos":"unknown","simulators":2,"simulators_reduced":2},"pending":true}}"""))!;
        Eq(Glass.Line(gl), "Not applied in macOS yet.");
        gl = Glass.Parse(J("""{"transparency":{"setting":"full","guest":{"setting":"full","macos":"unknown","simulators":2,"simulators_reduced":1}}}"""))!;
        Eq(Glass.Line(gl), "Simulator devices with reduced transparency: 1 of 2.");
        gl = Glass.Parse(J("""{"transparency":{"setting":"full","guest":null,"problem":"checking"}}"""))!;
        Eq(Glass.Line(gl), "Checking macOS…");
        gl = Glass.Parse(J("""{"transparency":{"setting":"reduced","guest":null,"pending":true,"problem":"no_wsmg","note":" WSM's tools aren't on the Mac yet. "}}"""))!;
        Eq(Glass.Line(gl), "WSM's tools aren't on the Mac yet.");   // wsmd's note comes first
        Eq(Glass.Line(Glass.Parse(J("""{"transparency":{"setting":"full","guest":null}}"""))!), "");
        Check(Glass.Parse(J("""{"sip":"on"}""")) == null && Glass.Parse(J("""{"transparency":"full"}""")) == null
              && Glass.Parse(J("""{"transparency":{"setting":"on"}}""")) == null && Glass.Parse(null) == null, "glass: no setting");
        Eq(Glass.Change("reduced").ToJsonString(), "{\"transparency\":\"reduced\"}");
        Eq(Glass.Unavailable(new ApiResult { Status = 200, Json = J("""{"sip":"on"}""") }, "wait"), "This version of WSM can't change this. Update WSM.");
        Eq(Glass.Unavailable(new ApiResult { Offline = true }, "wait"), "wait");
        Eq(Glass.Unavailable(new ApiResult { Status = 500, Json = J("""{"ok":false,"error":"boom"}""") }, "wait"), "boom");
        Eq(Glass.Ok(true), "Turn on visual effects");
        Eq(Glass.Ok(false), "Reduce transparency");
        Check(Glass.Done("full").StartsWith("Visual effects on.") && Glass.Done("reduced").StartsWith("Transparency reduced."), "glass: toast");
        Check(Glass.Explainer.Length == 4 && Glass.Explainer[1][0] == "With visual effects on:" && Glass.Explainer[2][0] == "What it costs:", "glass: dialog text");
        Check(Glass.Key != Sip.Path && Glass.Path == Sip.Path, "glass: own key on the shared endpoint");
        Task<ApiResult> GetGlass(string path) => Task.FromResult(new ApiResult { Status = 200, Json = both });
        Eq(Glass.ReadBack(GetGlass, "full")().Result, null);
        Eq(Glass.ReadBack(GetGlass, "reduced")().Result, "WSM took the change, but the visual effects setting reads back as full instead of reduced.");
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

        NavTests();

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

        // ---- slow is not down (the PC under load: Xcode starting, 100 % CPU, wsmd silent for 24 s and 35 s)
        // Timeouts while wsmd.exe runs: Busy, never a launch, never an error, however long.
        f = new FakeLauncher { Running = true }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Up, At(0));
        mac = new MacMachine(); mac.Observe(J("""{"state":"ready"}"""), false, At(0));
        for (int t = 5; t <= 35; t += 5) sv.Observe(Reach.Busy, At(t));
        Eq(sv.Phase, ServicePhase.Busy); Eq(f.Launches, 0); Check(sv.Error == null, "no error while busy");
        Check(sv.IsAlive && !sv.IsUp, "busy is alive (pages keep their state), not up");
        var chip = LifeView.ChipFor(sv, mac);
        Eq(chip.Text, "Mac is busy…"); Eq(chip.Tone, "neutral");
        Check(chip.Tip.Contains("Last known: Mac ready"), "busy chip keeps the last known state");
        Check(LifeView.BannerFor(sv, mac) == null, "no banner for a short stall");
        Eq(LifeView.OpeningNote(sv, mac), "Waiting for macOS…");
        Eq(LifeView.WaitingBadge(sv), ("Busy", "neutral"));
        // Refused while it runs (a full accept queue) is busy too.
        sv.Observe(Reach.Refused, At(40)); Eq(sv.Phase, ServicePhase.Busy); Eq(f.Launches, 0);
        // An answer: up again, at once.
        Check(sv.Observe(Reach.Up, At(41)), "busy -> up is a change"); Eq(sv.Phase, ServicePhase.Up);
        // Busy for two minutes without one answer: a calm banner that offers Restart service; still no error.
        for (int t = 50; t <= 170; t += 10) sv.Observe(Reach.Busy, At(t));
        Eq(sv.Phase, ServicePhase.Busy); Check(sv.LongBusy, "long busy");
        Check(LifeView.BannerFor(sv, mac) is { Error: false, Action: "Restart service" }, "long stall: calm banner with Restart service");
        Eq(f.Launches, 0);

        // ---- process gone: start it again, with backoff; an error only after about a minute of failed starts
        f = new FakeLauncher(); sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Up, At(0));
        sv.Observe(Reach.Busy, At(5));                       // a timeout, and wsmd.exe is gone (it crashed mid-request)
        Eq(sv.Phase, ServicePhase.Starting); Eq(f.Launches, 1); Eq(sv.Attempts, 1);
        Eq(LifeView.ChipFor(sv, mac).Text, "Starting WSM");
        Check(LifeView.BannerFor(sv, mac) is { Error: false, Progress: true, Title: "Starting WSM…" }, "calm starting banner with progress");
        sv.Observe(Reach.Refused, At(6)); Eq(f.Launches, 1);   // waiting out the 2 s backoff
        sv.Observe(Reach.Refused, At(7)); Eq(f.Launches, 2);
        sv.Observe(Reach.Refused, At(10)); Eq(f.Launches, 2); // next at 7 + 4 = 11
        sv.Observe(Reach.Refused, At(11)); Eq(f.Launches, 3);
        sv.Observe(Reach.Refused, At(19)); Eq(f.Launches, 4);
        sv.Observe(Reach.Refused, At(35)); Eq(f.Launches, 5);
        sv.Observe(Reach.Refused, At(64)); Eq(f.Launches, 5); Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(65)); Eq(f.Launches, 6); Eq(sv.Phase, ServicePhase.Starting);
        Check(LifeView.BannerFor(sv, mac) is { Error: false }, "no error banner during a minute of retries");
        sv.Observe(Reach.Refused, At(94)); Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(95));
        Eq(sv.Phase, ServicePhase.Failed); Eq(f.Launches, 6);
        Check(At(95) - At(5) >= TimeSpan.FromSeconds(60), "error only after 60+ s of failures with the process gone");
        Eq(sv.Error, "WSM's background service stopped right after starting (6 tries).");
        var b = LifeView.BannerFor(sv, mac);
        Check(b is { Error: true, Action: "Restart service", SecondAction: "Open logs" }, "failed: one real action and the logs");
        Check(b!.Message == sv.Error && !b.Message!.Contains("reopen"), "says what failed, never close and reopen");
        Eq(LifeView.ChipFor(sv, mac).Tone, "bad");
        sv.Observe(Reach.Refused, At(200)); Eq(f.Launches, 6);   // failed stays failed: no more tries until Restart
        Eq(LifeView.Waiting(sv), "WSM's background service didn't start.");
        // A later answer still recovers (started by the launcher's watchdog, say).
        Check(sv.Observe(Reach.Up, At(210)), "recovers");
        Eq(sv.Phase, ServicePhase.Up); Eq(sv.Attempts, 0); Check(sv.Error == null, "error cleared");

        // A wsmd we just started (process exists, port not bound yet) is Starting, not Busy, and isn't started twice.
        f = new FakeLauncher { StaysUp = true }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Refused, At(0)); Eq(f.Launches, 1);
        sv.Observe(Reach.Refused, At(3)); sv.Observe(Reach.Refused, At(10)); Eq(f.Launches, 1);
        Eq(sv.Phase, ServicePhase.Starting);
        sv.Observe(Reach.Refused, At(61)); Eq(sv.Phase, ServicePhase.Busy);   // still silent a minute later: it runs, so busy
        sv.Observe(Reach.Up, At(62)); Eq(sv.Phase, ServicePhase.Up);

        // A wsmd that already ran when the Manager opened but doesn't answer: busy, not "starting", no launch.
        f = new FakeLauncher { Running = true }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Busy, At(0)); Eq(sv.Phase, ServicePhase.Busy); Eq(f.Launches, 0);

        // Restart service: stops the running wsmd, forgets the tries, starts at the next poll.
        f = new FakeLauncher { Running = true }; sv = new ServiceSupervisor(f);
        sv.Observe(Reach.Busy, At(0));
        sv.Restart(At(50));
        Eq(f.Stops, 1); Eq(sv.Phase, ServicePhase.Starting); Eq(sv.Attempts, 0);
        sv.Observe(Reach.Refused, At(50)); Eq(f.Launches, 1);
        sv.Observe(Reach.Up, At(52)); Eq(sv.Phase, ServicePhase.Up);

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
        Eq(LifeView.OpeningNote(sv, mac), "Starting macOS…");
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
        Eq(LifeView.OpeningNote(sv, mac), "Opening");
        // A start that wsmd never acts on stops pretending after the grace period.
        mac = new MacMachine(); mac.Observe(Vm("stopped"), false, At(0));
        mac.Request(MacRequest.Start, At(0));
        for (int t = 2; t <= 88; t += 2) mac.Observe(Vm("stopped"), false, At(t));    // answered every 2 s
        Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("stopped"), false, At(90)); mac.Observe(Vm("stopped"), false, At(92));
        Eq(mac.Phase, MacPhase.NeedsAttention); Eq(mac.Detail, "macOS didn't start.");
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
        Eq(LifeView.OpeningNote(sv, mac), "Waking macOS…"); Eq(LifeView.ChipFor(sv, mac).Text, "Mac sleeping");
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

        // A start request's grace period doesn't run out while wsmd is busy: only fresh answers count.
        mac = new MacMachine(); mac.Observe(Vm("stopped"), false, At(0));
        mac.Request(MacRequest.Start, At(1));
        mac.Observe(Vm("stopped"), false, At(2));
        mac.Observe(Vm("stopped"), false, At(80));             // 78 s without an answer, then one
        Eq(mac.Phase, MacPhase.Starting);
        mac.Observe(Vm("starting"), false, At(82)); Eq(mac.Phase, MacPhase.Starting);

        SettingWriterTests();
        StreamTests();
    }

    // ---- setting changes against a fake wsmd: stalls (timeouts), refusals, errors, read-back
    sealed class FakeApi
    {
        public readonly Queue<ApiResult> Answers = new();
        public readonly List<(string Path, string Body, int Timeout)> Sent = new();
        public ApiResult Send(string path, string body, int timeout)
        {
            Sent.Add((path, body, timeout));
            return Answers.Count > 0 ? Answers.Dequeue() : new ApiResult { Status = 200, Json = J("""{"ok":true}""") };
        }
    }
    static ApiResult Stall() => new() { Offline = true };                   // no answer in time
    static ApiResult Refuse() => new() { Offline = true, Refused = true };  // nothing listening
    static ApiResult Ok() => new() { Status = 200, Json = J("""{"ok":true}""") };

    static void SettingWriterTests()
    {
        var waits = new List<TimeSpan>();
        Task NoDelay(TimeSpan t) { waits.Add(t); return Task.CompletedTask; }

        // Stalls twice under load, then answers: sent three times with the generous timeout, ok, nothing queued.
        var api = new FakeApi(); api.Answers.Enqueue(Stall()); api.Answers.Enqueue(Stall()); api.Answers.Enqueue(Ok());
        var w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(true), NoDelay);
        var r = w.Apply("/api/settings/notifications", """{"enabled":true}""").Result;
        Check(r.Ok, "ok after two stalls"); Eq(api.Sent.Count, 3);
        Check(api.Sent.All(x => x.Timeout == SettingWriter.SendTimeoutMs && x.Timeout >= 30_000), "generous timeout");
        Eq(string.Join(",", waits.Select(x => x.TotalSeconds)), "2,5");
        Eq(w.Applying, 0); Eq(w.Queued, 0);

        // Stalls every time: kept (queued), not an error; Resume applies it when wsmd answers again.
        api = new FakeApi(); for (int i = 0; i < 3; ++i) api.Answers.Enqueue(Stall());
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(true), NoDelay);
        r = w.Apply("/api/settings/notifications", """{"enabled":true}""").Result;
        Check(!r.Ok && r.Queued, "queued after it kept stalling"); Eq(w.Queued, 1); Check(w.IsQueued("/api/settings/notifications"), "queued by endpoint");
        // A newer value for the same endpoint replaces the queued one.
        api.Answers.Enqueue(Stall()); api.Answers.Enqueue(Stall()); api.Answers.Enqueue(Stall());
        r = w.Apply("/api/settings/notifications", """{"enabled":false}""").Result;
        Eq(w.Queued, 1);
        w.Resume().Wait();
        Eq(w.Queued, 0); Eq(api.Sent.Last().Body, """{"enabled":false}""");

        // Refused (wsmd restarting): waits for WSM, then sends again.
        api = new FakeApi(); api.Answers.Enqueue(Refuse()); api.Answers.Enqueue(Ok());
        var waited = 0;
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => { waited++; return Task.FromResult(true); }, NoDelay);
        r = w.Apply("/api/settings/links", """{"default":"mac"}""").Result;
        Check(r.Ok, "ok once wsmd is back"); Eq(waited, 1); Eq(api.Sent.Count, 2);
        // ... and if WSM didn't come back: queued, not an error.
        api = new FakeApi(); api.Answers.Enqueue(Refuse());
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(false), NoDelay);
        r = w.Apply("/api/settings/links", "{}").Result;
        Check(r.Queued, "queued while WSM is down"); Eq(api.Sent.Count, 1);

        // An answer with an error: not retried, and the words are wsmd's own (or its HTTP status).
        api = new FakeApi(); api.Answers.Enqueue(new ApiResult { Status = 409, Json = J("""{"ok":false,"error":"macOS is not running"}""") });
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(true), NoDelay);
        r = w.Apply("/api/settings/devices", "{}").Result;
        Check(!r.Ok && !r.Queued, "error answer"); Eq(api.Sent.Count, 1);
        Eq(SettingWriter.Describe(r, "Couldn't change the setting"), "Couldn't change the setting: macOS is not running");
        Eq(SettingWriter.Describe(new ApiResult { Status = 500, Raw = "boom" }, "Couldn't change the setting"), "Couldn't change the setting: WSM answered HTTP 500 (boom).");

        // Read back: a value that didn't stick is an error with what came back; one that did is ok.
        var patch = new JsonObject { ["enabled"] = true };
        api = new FakeApi();
        Task<ApiResult> Get(string path) => Task.FromResult(new ApiResult { Status = 200, Json = J("""{"enabled":false,"show_body":true}""") });
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(true), NoDelay);
        r = w.Apply("/api/settings/notifications", patch, SettingWriter.ReadBack(Get, "/api/settings/notifications", patch)).Result;
        Check(!r.Ok, "read back caught it"); Eq(r.Error, "WSM took the change, but enabled reads back as false instead of true.");
        Task<ApiResult> GetOk(string path) => Task.FromResult(new ApiResult { Status = 200, Json = J("""{"enabled":true}""") });
        r = w.Apply("/api/settings/notifications", patch, SettingWriter.ReadBack(GetOk, "/api/settings/notifications", patch)).Result;
        Check(r.Ok, "read back ok");
        Task<ApiResult> GetStall(string path) => Task.FromResult(Stall());
        r = w.Apply("/api/settings/notifications", patch, SettingWriter.ReadBack(GetStall, "/api/settings/notifications", patch)).Result;
        Check(r.Ok, "a read-back without an answer doesn't claim a failure");

        // Two settings on one endpoint (SIP and visual effects): their own keys, so a queued one isn't replaced by the
        // other, and Resume sends both to the endpoint.
        api = new FakeApi(); for (int i = 0; i < 6; ++i) api.Answers.Enqueue(Stall());
        w = new SettingWriter((p, b, t) => Task.FromResult(api.Send(p, b, t)), _ => Task.FromResult(true), NoDelay);
        r = w.Apply(Sip.Path, Sip.Change("off")).Result;
        var r2 = w.Apply(Glass.Path, Glass.Change("reduced"), null, Glass.Key).Result;
        Check(r.Queued && r2.Queued, "both queued"); Eq(w.Queued, 2);
        Check(w.IsQueued(Sip.Path) && w.IsQueued(Glass.Key), "queued by key");
        api.Sent.Clear();
        w.Resume().Wait();
        Eq(w.Queued, 0);
        Eq(string.Join(" ", api.Sent.Select(x => x.Path + " " + x.Body).OrderBy(x => x)),
           "/api/settings/macos {\"sip\":\"off\"} /api/settings/macos {\"transparency\":\"reduced\"}");
        // While one is in flight, a change to the other doesn't supersede it.
        var gate = new TaskCompletionSource<ApiResult>();
        var sent = new List<string>();
        w = new SettingWriter((p, b, t) => { sent.Add(b); return sent.Count == 1 ? gate.Task : Task.FromResult(Ok()); }, _ => Task.FromResult(true), NoDelay);
        var first = w.Apply(Sip.Path, Sip.Change("on"));
        r2 = w.Apply(Glass.Path, Glass.Change("full"), null, Glass.Key).Result;
        gate.SetResult(Ok());
        r = first.Result;
        Check(r.Ok && !r.Superseded && r2.Ok && !r2.Superseded, "neither superseded"); Eq(sent.Count, 2);
    }
}

static partial class Tests
{
    // ---- NavMap (src/wsm-manager-winui/NavMap.cs): the six pages, and every former page's tag and title (--page, the
    // tray's --snapshots, search, palette, Navigate("Network")) landing on its new page and section.
    static void NavTests()
    {
        string? Show(string? name) => NavMap.Resolve(name) is { } t ? (t.Section is { } s ? $"{t.Tag}/{s}" : t.Tag) : null;
        // the new pages by tag and title: the page itself
        Eq(NavMap.Pages.Length, 6);
        foreach (var p in NavMap.Pages)
        {
            Eq(Show(p.Tag), p.Tag);
            Eq(Show(p.Title), p.Tag);
        }
        Eq(NavMap.Default, "Apps");
        Eq(NavMap.Title("FilesNetwork"), "Files & Network");
        // every former page by its old tag and title: its page and section; a name that is also a new page's ("Apps",
        // "Settings") is the new page, scrolled nowhere
        foreach (var m in NavMap.Moved)
            foreach (var name in new[] { m.OldTag, m.OldTitle })
            {
                var isPage = NavMap.Pages.Any(p => p.Tag == name || p.Title == name);
                Eq(Show(name), isPage ? m.Tag : $"{m.Tag}/{m.Section}");
            }
        Eq(Show("Library"), "Apps/apps");
        Eq(Show("Apps"), "Apps");
        Eq(Show("Settings"), "Settings");
        Eq(Show("General"), "Settings/general");
        Eq(Show("Snapshots"), "Mac/snapshots");                  // the tray's --snapshots
        Eq(Show("Running on the Mac"), "Mac/running");
        Eq(Show("Desktop"), "Mac/desktop");
        Eq(Show("Network"), "FilesNetwork/network");
        Eq(Show("Links"), "FilesNetwork/links");
        Eq(Show("MacSettings"), "Settings/mac");
        Eq(Show("Mac settings"), "Settings/mac");
        Eq(Show("Memory"), "Resources/memory");
        Eq(Show("Developer"), "Apps/developer");
        Eq(Show("Configuration"), "Settings/configuration");
        Eq(Show("Notifications"), "DevicesNotifications/notifications");
        Eq(Show("Free up space"), "Resources/storage");
        // any case, spaces around
        Eq(Show("snapshots"), "Mac/snapshots");
        Eq(Show("MACSETTINGS"), "Settings/mac");
        Eq(Show("  files & network "), "FilesNetwork");
        Eq(Show("devicesnotifications"), "DevicesNotifications");
        Eq(Show("library"), "Apps/apps");
        // Page/section, the page by any of its names
        Eq(Show("Mac/desktop"), "Mac/desktop");
        Eq(Show("mac/DESKTOP"), "Mac/desktop");
        Eq(Show("Settings/mac"), "Settings/mac");
        Eq(Show("FilesNetwork/network"), "FilesNetwork/network");
        Eq(Show("Resources/storage"), "Resources/storage");
        Eq(Show("Library/developer"), "Apps/developer");
        Eq(Show("Mac/nothing"), "Mac");                           // unknown section: the page
        Eq(Show("Nothing/desktop"), null);
        // unknown
        Eq(Show("Nothing"), null);
        Eq(Show(""), null);
        Eq(Show(null), null);
        Eq(Show("Setup"), null);                                  // the wizard is a switch of its own (StartOptions)

        // the host pages (Pages/<Tag>Page.xaml + .xaml.cs) list exactly the sections NavMap names, with the same title.
        // Each needs its XAML file: Frame.Navigate creates a page through the XAML type information, and a page that
        // has no XAML is missing there, so navigating to it crashes natively (0xC0000005 in Frame.Navigate).
        var src = typeof(Tests).Assembly.GetCustomAttributes(typeof(System.Reflection.AssemblyMetadataAttribute), false)
            .OfType<System.Reflection.AssemblyMetadataAttribute>().FirstOrDefault(a => a.Key == "WinUiSrc")?.Value;
        Check(src != null && Directory.Exists(src), $"WinUiSrc {src}");
        if (src == null || !Directory.Exists(src)) return;
        var known = NavMap.Moved.Select(m => (m.Tag, m.Section)).Concat(NavMap.Added.Select(a => (a.Tag, a.Section))).ToList();
        Eq(known.Distinct().Count(), known.Count);
        foreach (var p in NavMap.Pages)
        {
            var xaml = Path.Combine(src, "Pages", p.Tag + "Page.xaml");
            Check(File.Exists(xaml), xaml);
            if (File.Exists(xaml))
            {
                var x = File.ReadAllText(xaml);
                Check(x.Contains($"x:Class=\"WsmManager.Pages.{p.Tag}Page\"") && x.Contains("<local:SectionPage") && x.Contains("xmlns:local=\"using:WsmManager\""),
                    $"{p.Tag}Page.xaml is a local:SectionPage with x:Class WsmManager.Pages.{p.Tag}Page");
            }
            var file = xaml + ".cs";
            Check(File.Exists(file), file);
            if (!File.Exists(file)) continue;
            var code = File.ReadAllText(file);
            Check(code.Contains($"partial class {p.Tag}Page : SectionPage") && code.Contains("InitializeComponent();"),
                $"{p.Tag}Page is partial and calls InitializeComponent");
            Check(code.Contains($"Build(\"{p.Title}\""), $"{p.Tag}Page is titled {p.Title}");
            var keys = System.Text.RegularExpressions.Regex.Matches(code, @"new\(""([a-z][a-z0-9]*)"",").Select(x => x.Groups[1].Value).ToList();
            var want = known.Where(k => k.Tag == p.Tag).Select(k => k.Section).ToList();
            Check(keys.Count > 0 && keys.OrderBy(k => k).SequenceEqual(want.OrderBy(k => k)),
                $"{p.Tag}Page sections [{string.Join(",", keys)}], NavMap [{string.Join(",", want)}]");
        }
    }
}
