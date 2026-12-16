// Mac > Memory (docs/adaptive-memory.md): adaptive memory's settings (GET/POST /api/settings/memory), the live numbers
// (/api/vm/status adaptive_memory), a status line, the release check and a short history. Pure (no WinUI):
// tests/manager-winui/unit.
using System.Text.Json.Nodes;
namespace WsmManager;

public static class Memory
{
    public const string Path = "/api/settings/memory";
    public const int MinLimitMib = 2048, LimitStepMib = 512;
    public const double HistorySeconds = 600;   // the chart keeps the last 10 minutes

    // memory.json as wsmd answers it. Release: auto | off | trim | trim-reset. OffReason: WSM turned release off itself.
    public sealed record Settings(bool Adaptive, int LimitMib, string Release, string OffReason);

    // DeviceHost::memory_json(): what macOS reports through the bus and what QEMU uses on Windows.
    public sealed record Live(bool BusOpen, bool Reported, bool Active, bool Stale, int TotalMib, int UsedMib, int AllowanceMib,
                              int BalloonMib, int HeadroomMib, int QemuWsMib, string Effective, string Started, string Reason, string BusProblem)
    {
        public static readonly Live None = new(false, false, false, false, 0, 0, 0, 0, 0, 0, "", "", "", "");
    }

    public sealed record Status(string Badge, string Tone, string Line);

    public static Settings? ParseSettings(JsonNode? j)
    {
        if (j == null || !j.B("ok") || j.S("release") is not { Length: > 0 } release) return null;
        return new Settings(j.B("adaptive", true), j.I("limit_mib"), release, j.S("off_reason") ?? "");
    }

    public static Live ParseLive(JsonNode? s)
    {
        if (s is not JsonObject) return Live.None;
        return new Live(s.B("bus_open"), s.B("reported"), s.B("active"), s.B("stale"), s.I("total_mib"), s.I("used_mib"),
                        s.I("allowance_mib"), s.I("balloon_mib"), s.I("headroom_mib"), s.I("qemu_ws_mib"), s.S("release") ?? "",
                        s.S("started_release") ?? "", s.S("reason") ?? "", s.N("bus").S("problem") ?? "");
    }

    // The release mode a list shows: Auto, Trim, Off, and the older trim-reset when it is the setting.
    public static IReadOnlyList<string> ReleaseChoices(string current) =>
        current == "trim-reset" ? new[] { "auto", "trim", "trim-reset", "off" } : new[] { "auto", "trim", "off" };
    public static string ReleaseTitle(string r) => r switch
    {
        "auto" => "Auto",
        "trim" => "Trim",
        "trim-reset" => "Trim and reset",
        "discard" => "Discard",
        "off" => "Off",
        _ => r,
    };

    // The status line, in the order a person would ask: is it on, does it run, does Windows get memory back.
    public static Status StatusOf(Settings? s, Live l, string runtime, bool offline, string noService)
    {
        if (offline) return new("No connection", "bad", noService);
        if (s == null) return new("Not in this version", "neutral", "This version of WSM has no adaptive memory. Update WSM.");
        if (!s.Adaptive) return new("Off", "neutral", "Off: you turned adaptive memory off. macOS keeps all of its memory.");
        if (s.OffReason.Length > 0)
            return new("Off", "bad", $"Off because {Lower(s.OffReason)}. Choose Auto under Give memory back to try again.");
        if (runtime is "stopped" or "not_installed" or "crashed" or "unreachable" or "unknown")
            return new("Mac is off", "neutral", "Starts working when macOS runs.");
        if (l.Started.Length > 0 && l.Effective.Length > 0 && l.Started != l.Effective)
            return new("Waiting for restart", "busy",
                       $"Waiting for restart: macOS started with {ReleaseTitle(l.Started)}. Restart macOS to use {ReleaseTitle(l.Effective)}.");
        if (!l.BusOpen)
            return runtime == "ready"
                ? new("Not connected", "bad", "Off because macOS isn't connected to WSM" + (l.BusProblem.Length > 0 ? $": {l.BusProblem}." : "."))
                : new("Waiting for macOS", "busy", "Waiting for macOS to start.");
        if (!l.Reported)
            return new("Waiting for macOS", "busy",
                       "Waiting for macOS: it isn't reporting its memory yet. WSM sets this up once its tools are in macOS (wsmg memory setup in a Mac terminal says why not).");
        if (l.Reason.StartsWith("safety", StringComparison.Ordinal))
            return new("Gave it all back", "bad", $"macOS has all of its memory for now ({l.Reason}). It tries again by itself later.");
        if (!l.Active)
            return new("Not steering", "busy", "macOS reports its memory but isn't giving any back" + (l.Reason.Length > 0 ? $": {l.Reason}." : "."));
        if (s.Release == "off" || l.Effective == "off")
            return new("Partly on", "neutral", "macOS gives memory back, but Windows keeps it: choose Auto under Give memory back.");
        if (l.Stale) return new("Not updating", "busy", "macOS stopped reporting a few seconds ago.");
        return new("Working", "good",
                   $"Working: macOS uses {Gb(l.UsedMib)}, may use {Gb(l.AllowanceMib)}; {Gb(l.BalloonMib)} given back to Windows.");
    }

    // The ceiling slider: 2 GB up to macOS's RAM; its right end is "no limit" (0).
    public static int SliderMax(int ramMib) => Math.Max(MinLimitMib + LimitStepMib, ramMib / LimitStepMib * LimitStepMib);
    public static int LimitToSlider(int limitMib, int max) => limitMib <= 0 ? max : Math.Clamp(limitMib, MinLimitMib, max);
    public static int SliderToLimit(double value, int max)
    {
        var v = (int)Math.Round(value / LimitStepMib) * LimitStepMib;
        return v >= max ? 0 : Math.Max(MinLimitMib, v);
    }
    public static string LimitText(int limitMib) => limitMib <= 0 ? "No limit" : $"At most {Gb(limitMib)}";

    // POST bodies.
    public static JsonObject Adaptive(bool on) => new() { ["adaptive"] = on };
    public static JsonObject Limit(int mib) => new() { ["limit_mib"] = mib };
    public static JsonObject Release(string r) => new() { ["release"] = r };

    // A change of release applies at the next start of macOS: wsmd says so in a note.
    public static bool NeedsRestart(JsonNode? answer) => answer.S("note") is { Length: > 0 };

    // "Check now": the release check wsmd keeps (state.verify), in words, like `wsm memory verify`.
    public sealed record Check(string Title, string Tone, string Text);
    public static Check CheckOf(JsonNode? state)
    {
        if (!state.B("bus_open")) return new("Nothing to check", "neutral", "macOS isn't connected to WSM's bus (macOS is off, or it started without adaptive memory).");
        if (state.N("verify") is not JsonObject v) return new("No check yet", "neutral", "macOS hasn't reported yet, or QEMU's process can't be read.");
        var verdict = v.S("verdict") ?? "";
        string Mb(string k) => Gb(v.I(k));
        var detail = $"Given back by macOS: {Mb("given_mib")} in {v.I("baseline_age_s")} s. QEMU's working set fell by {Mb("qemu_ws_drop_mib")} ({v.I("ratio_pct")}%), now {Mb("qemu_ws_mib")}. Windows' available memory rose by {Mb("pc_avail_gain_mib")}.";
        return verdict switch
        {
            "returned" => new("Windows got the memory back", "good", detail),
            "partly" => new("Windows got part of it back", "busy", detail),
            "kept" => new("Windows kept the memory", "bad", detail + " Is Give memory back set to Off? Choose Auto, then restart macOS."),
            "idle" => new("Nothing given back yet", "neutral", "macOS hasn't given memory back since the check started. Check again in a minute."),
            _ => new("Checking", "busy", "The check needs a few more samples."),
        };
    }

    // Advanced (set in macOS through /api/guest/settings: wsmg settings memory-headroom / memory-shrink).
    public static readonly string[] AdvancedIds = { "memory-headroom", "memory-shrink" };
    public static string AdvancedTitle(string id, string choice) => (id, choice) switch
    {
        ("memory-headroom", "small") => "Small (512 MB)",
        ("memory-headroom", "normal") => "Normal (1 GB)",
        ("memory-headroom", "large") => "Large (2 GB)",
        ("memory-shrink", "slow") => "Slow (256 MB a step)",
        ("memory-shrink", "normal") => "Normal (1 GB a step)",
        ("memory-shrink", "fast") => "Fast (2 GB a step)",
        _ => MacSettings.ChoiceTitle(id, choice),
    };

    public static string Gb(int mib) => mib <= 0 ? "0 GB" : $"{mib / 1024.0:0.0} GB";
    static string Lower(string s) => s.Length > 0 ? char.ToLowerInvariant(s[0]) + s[1..].TrimEnd('.') : s;

    // The chart: samples of the last 10 minutes, kept while the Manager runs (pages come and go).
    public sealed record Sample(double T, int Used, int Allowance, int QemuWs);
    public sealed class History
    {
        readonly List<Sample> samples = new();
        public IReadOnlyList<Sample> Samples => samples;
        public void Add(double t, Live l)
        {
            if (!l.Reported) return;
            if (samples.Count > 0 && t <= samples[^1].T) return;   // one per refresh
            samples.Add(new Sample(t, l.UsedMib, l.AllowanceMib, l.QemuWsMib));
            samples.RemoveAll(s => s.T < t - HistorySeconds);
        }
        public void Clear() => samples.Clear();
        public int Max => samples.Count == 0 ? 0 : samples.Max(s => Math.Max(s.Used, Math.Max(s.Allowance, s.QemuWs)));

        // One line's points in a box w x h: time runs right to `now`, 0 at the bottom, `top` MiB at the top.
        public List<(double X, double Y)> Line(Func<Sample, int> value, double w, double h, double now, int top)
        {
            var pts = new List<(double, double)>();
            if (w <= 0 || h <= 0 || top <= 0) return pts;
            foreach (var s in samples)
            {
                var v = value(s);
                if (v <= 0) continue;   // QEMU's working set is not always known
                pts.Add((w * (1 - (now - s.T) / HistorySeconds), h - 1 - (h - 2) * Math.Min(1.0, v / (double)top)));
            }
            return pts;
        }
    }
    public static readonly History Recent = new();
}
