using Microsoft.UI.Xaml;
namespace WsmManager;
public partial class App : Application
{
    public static MainWindow? Main;
    public static StartOptions Options = new();
    public App()
    {
        InitializeComponent();
        // --screenshot runs unattended (scripts/smoke-winui.ps1): a crash must end the run with a code and a reason,
        // not leave a dialog or a half-drawn window behind.
        UnhandledException += (_, e) =>
        {
            if (Options.Screenshot == null) return;
            Shot.Fail($"Unhandled exception: {e.Exception}");
            e.Handled = true;
        };
    }
    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        // WsmManager.exe passes its switches on: --settings, --setup, --snapshots (= --page Snapshots),
        // --page <name>, --screenshot <file.png>. --state <name> pins the header chip and banner (Lifecycle.States).
        Options = StartOptions.Parse(Environment.GetCommandLineArgs());
        if (Options.State != null) Lifecycle.Pin(Options.State);
        Main = new MainWindow(Options.Page, Options.Setup);
        Main.Activate();
        if (Options.Screenshot != null) _ = Shot.TakeAsync(Main, Options.Screenshot);
    }
}

// Startup switches. A page is named by its tag or its title in MainWindow.PageList ("Snapshots", "Apps", "General",
// "Library", "Settings", ...), case-insensitive; "Setup" opens the setup wizard.
public sealed class StartOptions
{
    public string? Page;
    public bool Setup;
    public string? Screenshot;
    public string? State;
    public static StartOptions Parse(string[] argv)
    {
        var o = new StartOptions();
        for (int i = 1; i < argv.Length; ++i)
        {
            var a = argv[i];
            if (a == "--settings") o.Page ??= "Settings";
            else if (a == "--snapshots") o.Page ??= "Snapshots";
            else if (a == "--setup") o.Setup = true;
            else if (a == "--page" && i + 1 < argv.Length) o.Page = argv[++i];
            else if (a == "--screenshot" && i + 1 < argv.Length) o.Screenshot = Path.GetFullPath(argv[++i]);
            else if (a == "--state" && i + 1 < argv.Length) o.State = argv[++i].ToLowerInvariant();
        }
        if (o.Page != null && o.Page.Equals("Setup", StringComparison.OrdinalIgnoreCase)) { o.Setup = true; o.Page = null; }
        return o;
    }
    // The tag of a page given by tag or title; null when there is no such page.
    public static string? PageTag(string? name)
    {
        if (string.IsNullOrWhiteSpace(name)) return null;
        foreach (var p in MainWindow.PageList)
            if (p.Tag.Equals(name, StringComparison.OrdinalIgnoreCase) || p.Title.Equals(name, StringComparison.OrdinalIgnoreCase)) return p.Tag;
        return null;
    }
}
