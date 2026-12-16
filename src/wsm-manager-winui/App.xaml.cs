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
            Diag.Error("Unhandled exception", e.Exception);
            if (Options.Screenshot == null) return;
            Shot.Fail($"Unhandled exception: {e.Exception}");
            e.Handled = true;
        };
    }
    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        // WsmManager.exe passes its switches on: --settings (= --page Settings), --setup, --snapshots (= --page
        // Snapshots: the Mac page's Snapshots section), --page <name>, --screenshot <file.png>. --state <name> pins the header chip and banner (Lifecycle.States).
        // --isolate with --page Page/section makes only that section of the page (a check: which section crashes).
        Options = StartOptions.Parse(Environment.GetCommandLineArgs());
        Diag.Begin();
        if (Options.State != null) Lifecycle.Pin(Options.State);
        Main = new MainWindow(Options.Page, Options.Setup);
        Main.Activate();
        if (Options.Screenshot != null) _ = Shot.TakeAsync(Main, Options.Screenshot);
    }
}

// Startup switches. --page takes anything NavMap.Resolve takes, case-insensitive: one of the six pages by tag or title
// ("Mac", "Files & Network", "FilesNetwork"), a former page by its old tag or title, now a section ("Snapshots",
// "Library", "MacSettings", "Running on the Mac"), or "Page/section" ("Mac/desktop"); "Setup" opens the setup wizard.
public sealed class StartOptions
{
    public string? Page;
    public bool Setup;
    public string? Screenshot;
    public string? State;
    public bool Isolate;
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
            else if (a == "--isolate") o.Isolate = true;
        }
        if (o.Page != null && o.Page.Equals("Setup", StringComparison.OrdinalIgnoreCase)) { o.Setup = true; o.Page = null; }
        return o;
    }
    // Where --page <name> goes, as MainWindow.Navigate takes it ("Mac/snapshots", or "Mac" for the page alone);
    // null when NavMap doesn't know the name.
    public static string? PageTag(string? name) =>
        NavMap.Resolve(name) is { } t ? (t.Section is { } sec ? $"{t.Tag}/{sec}" : t.Tag) : null;
}
