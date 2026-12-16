using Microsoft.UI.Xaml.Controls;
namespace WsmManager;

// Where the Manager got to when it failed while showing a page.
// - Step: a breadcrumb, appended and flushed before the step is tried. A native crash (0xC0000005 in Frame.Navigate)
//   ends the process without UnhandledException, so the last line names the page or section that was being made.
//   With --screenshot it goes to <file.png>.progress.txt (new for each run; scripts/smoke-winui.ps1 prints its last
//   line when a run fails); with WSM_MANAGER_TRACE=1 also to <WSM root>\logs\manager-ui.log.
// - Error: a failure that was caught (a section that threw while it was made, a navigation that failed). Always
//   logged to manager-ui.log; shown as a toast; with --screenshot the run still takes its picture but then exits 3
//   with the errors in <file.png>.error.txt (Shot).
public static class Diag
{
    static readonly object gate = new();
    static readonly bool trace = Environment.GetEnvironmentVariable("WSM_MANAGER_TRACE") == "1";
    static readonly List<string> errors = new();

    public static string? Last { get; private set; }
    public static IReadOnlyList<string> Errors { get { lock (gate) return errors.ToList(); } }

    static string? ProgressFile => App.Options.Screenshot is { } p ? p + ".progress.txt" : null;
    static string LogFile => Path.Combine(WsmRoot.Path, "logs", "manager-ui.log");

    // Called once at startup: a run's breadcrumbs start empty.
    public static void Begin()
    {
        try { if (ProgressFile is { } f) { Directory.CreateDirectory(Path.GetDirectoryName(f)!); File.WriteAllText(f, ""); } } catch { }
        Step($"start {string.Join(' ', Environment.GetCommandLineArgs().Skip(1))}");
    }

    public static void Step(string what)
    {
        var line = $"{DateTime.Now:HH:mm:ss.fff} {what}";
        lock (gate)
        {
            Last = what;
            Append(ProgressFile, line);
            if (trace) Append(LogFile, line);
        }
    }

    public static void Error(string what, Exception? e)
    {
        var text = e == null ? what : $"{what}: {e}";
        lock (gate)
        {
            errors.Add(text);
            var line = $"{DateTime.Now:HH:mm:ss.fff} FAILED {text}";
            Append(ProgressFile, line);
            Append(LogFile, line);
        }
        if (App.Options.Screenshot != null) return;
        try { Ui.Toast($"{what}: {e?.Message ?? "failed"}", InfoBarSeverity.Error); } catch { }
    }

    static void Append(string? file, string line)
    {
        if (file == null) return;
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(file)!);
            using var w = new StreamWriter(file, append: true);
            w.WriteLine(line);
            w.Flush();
        }
        catch { }
    }
}
