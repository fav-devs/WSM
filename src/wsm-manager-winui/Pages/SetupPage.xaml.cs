using System.Text.Json.Nodes;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Documents;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// First-time setup, ported from src/wsm-manager/setup.js. The user picks resources, reviews the plan and presses
// Install (which is also the acceptance of Apple's license, stated right above the button), then watches progress.
public sealed partial class SetupPage : Page
{
    static readonly string[] Steps = { "welcome", "runtime", "review", "install" };
    static readonly string[] StepNames = { "Welcome", "Resources", "Review", "Install" };
    static readonly (int Mib, string Note)[] MemChoices = { (4096, "Light use"), (5120, "Recommended"), (6144, ""), (8192, "Heavier apps"), (12288, ""), (16384, "Development tools"), (24576, "") };
    static readonly (int Cpus, string Note)[] CpuChoices = { (2, "Minimum"), (4, "Recommended"), (6, ""), (8, "Heavier apps"), (12, "") };
    // The checklist; States are the daemon's setup states that belong to each stage.
    static readonly (string Name, string[] States)[] Phases =
    {
        ("Check this PC", new[] { "preparing", "creating" }),
        ("Download macOS from Apple", new[] { "downloading" }),
        ("Install macOS", new[] { "booting", "disk", "copying", "installing" }),
        ("First start", new[] { "first_boot" }),
        ("Finish", new[] { "finishing" }),
    };
    static readonly string[] Indeterminate = { "downloading", "copying", "preparing", "creating", "booting", "disk" };

    string step = "welcome";
    int gen;                                  // bumps on every view change, so an old poll loop stops
    ApiResult? env;                           // /api/setup/plan
    JsonNode? res;                            // /api/settings/resources
    int choiceMib, choiceCpus;
    string resWarn = "";
    int failures, idleCount;
    bool sawActive;
    string? lastState;
    DateTime? startedAt;

    // Install view parts
    TextBlock? stageTitle, pct, detail, meta;
    ProgressBar? bar;
    readonly List<(FontIcon Mark, ProgressRing Ring, TextBlock Name, TextBlock When)> phaseRows = new();
    StackPanel? errArea;
    InfoBar? connNote, idleNote;

    JsonNode? E => env is { Offline: false } ? env.Json : null;

    public SetupPage() => InitializeComponent();

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        var s = (await Api.Get("/api/setup/progress")).Json;
        var state = s.S("state");
        if (state is { } st && st != "idle" && st != "failed" && st != "ready") { env = await Api.Get("/api/setup/plan"); await Go("install"); }
        else if (state == "failed") { env = await Api.Get("/api/setup/plan"); lastState = "installing"; await Go("install"); }
        else await Go("welcome");
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => gen++;

    async Task Go(string to)
    {
        gen++;
        step = to;
        SyncRail();
        Bar.Children.Clear();
        Pane.Children.Clear();
        connNote = idleNote = null;
        switch (to)
        {
            case "welcome": await Welcome(); break;
            case "runtime": await Runtime(); break;
            case "review": await Review(); break;
            case "install": Install(); break;
            case "done": Done(); break;
        }
        Scroll.ChangeView(null, 0, null, true);
        foreach (var b in Bar.Children.OfType<Button>().Reverse()) if (b.IsEnabled) { b.Focus(FocusState.Programmatic); break; }
    }

    void SyncRail()
    {
        Rail.Children.Clear();
        int cur = Array.IndexOf(Steps, step);
        for (int i = 0; i < Steps.Length; ++i)
        {
            bool done = i < cur || step == "done", now = i == cur && step != "done";
            var circle = new Border
            {
                Width = 24, Height = 24, CornerRadius = new CornerRadius(12), BorderThickness = new Thickness(1),
                BorderBrush = Brush(now || done ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush"),
                Background = Brush(done ? "AccentFillColorDefaultBrush" : "ControlFillColorTransparentBrush"),
                Child = done
                    ? new FontIcon { Glyph = "\uE73E", FontSize = 12, Foreground = Brush("TextOnAccentFillColorPrimaryBrush") }
                    : new TextBlock { Text = (i + 1).ToString(), FontSize = 12, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center },
            };
            var label = new TextBlock { Text = StepNames[i], VerticalAlignment = VerticalAlignment.Center, FontWeight = now ? FontWeights.SemiBold : FontWeights.Normal,
                Foreground = Brush(now || done ? "TextFillColorPrimaryBrush" : "TextFillColorSecondaryBrush") };
            var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Padding = new Thickness(8, 6, 8, 6), CornerRadius = new CornerRadius(4),
                Background = now ? Brush("SubtleFillColorSecondaryBrush") : null, Children = { circle, label } };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(row, $"Step {i + 1}, {StepNames[i]}{(done ? ", done" : now ? ", current step" : "")}");
            Rail.Children.Add(row);
        }
    }

    // ---------- building blocks ----------
    static Brush Brush(string key) => (Brush)Application.Current.Resources[key];
    void H(string text) => Pane.Children.Add(new TextBlock { Text = text, Style = (Style)Application.Current.Resources["TitleTextBlockStyle"], TextWrapping = TextWrapping.Wrap });
    void Lede(string text) => Pane.Children.Add(new TextBlock { Text = text, TextWrapping = TextWrapping.Wrap, Foreground = Brush("TextFillColorSecondaryBrush") });
    static TextBlock Fine(string text) => new() { Text = text, TextWrapping = TextWrapping.Wrap, Style = (Style)Application.Current.Resources["Note"] };
    void Points(params (string Glyph, string Title, string Text)[] points)
    {
        var list = new StackPanel { Spacing = 16, Margin = new Thickness(0, 8, 0, 0) };
        foreach (var (g, t, x) in points)
        {
            var grid = new Grid { ColumnSpacing = 14 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.ColumnDefinitions.Add(new ColumnDefinition());
            grid.Children.Add(new FontIcon { Glyph = g, FontSize = 20, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 2, 0, 0), Foreground = Brush("AccentTextFillColorPrimaryBrush") });
            var text = new StackPanel { Spacing = 2, Children = { new TextBlock { Text = t, FontWeight = FontWeights.SemiBold, TextWrapping = TextWrapping.Wrap }, new TextBlock { Text = x, TextWrapping = TextWrapping.Wrap, Foreground = Brush("TextFillColorSecondaryBrush") } } };
            Grid.SetColumn(text, 1);
            grid.Children.Add(text);
            list.Children.Add(grid);
        }
        Pane.Children.Add(list);
    }
    // wsmd isn't answering: the lifecycle host is starting it. Say so, and show this step again once it answers. Only if
    // it didn't start: what failed, with Restart service and Open logs.
    void WaitForService(string at, Panel where)
    {
        if (Lifecycle.Service.Phase == ServicePhase.Failed)
        {
            Notice(InfoBarSeverity.Error, "WSM's background service didn't start", Lifecycle.Service.Error ?? "", where);
            Foot("Open logs", () => { Lifecycle.OpenLogs(); return Task.CompletedTask; });
            Foot("Restart service", async () => { Lifecycle.RestartService(); env = null; await Go(at); });
            return;
        }
        Notice(InfoBarSeverity.Informational, "Starting WSM…", "This page continues by itself.", where);
        var g = gen;
        _ = Resume();
        async Task Resume()
        {
            await Lifecycle.WhenServiceUpAsync(TimeSpan.FromMinutes(2));
            if (g == gen) { env = null; await Go(at); }
        }
    }

    static InfoBar Notice(InfoBarSeverity sev, string title, string text, Panel where)
    {
        var n = new InfoBar { Severity = sev, Title = title, Message = text, IsOpen = true, IsClosable = false };
        where.Children.Add(n);
        return n;
    }
    Button Foot(string label, Func<Task> run, bool primary = false, bool disabled = false)
    {
        var b = new Button { Content = label, IsEnabled = !disabled, MinWidth = 96 };
        if (primary) b.Style = (Style)Application.Current.Resources["AccentButtonStyle"];
        b.Click += async (_, _) => await run();
        Bar.Children.Add(b);
        return b;
    }
    static string Gb(double bytes) => Fmt.GbBytes(bytes);

    // ---------- welcome ----------
    async Task Welcome()
    {
        if (env == null || env.Offline) env = await Api.Get("/api/setup/plan");
        var e = E;
        H("Set up macOS for WSM");
        Lede("WSM runs Mac apps inside a private macOS runtime on this PC. Each app opens in its own Windows window. This sets up that runtime once.");
        bool reuse = e.B("reuse_installer");
        Points(
            ("\uE737", "Apps get their own windows", "No macOS desktop. Apps appear on your Windows desktop, in Start and on the taskbar."),
            ("\uE950", "Memory only while apps are open", "macOS rests or shuts down when you are done, and Windows gets the memory back."),
            ("\uE896", reuse ? "Nothing to download" : "Downloaded from Apple",
                (reuse ? "The macOS installer is already on this PC." : $"About {Gb(e.D("download_bytes", 13.1e9))}. WSM downloads macOS directly from Apple and never redistributes it.")
                + $" Setup takes about {Fmt.Minutes(e.I("minutes", 45))} and about {Gb(e.D("disk_needed_bytes", 40e9))} of free space while it runs."));
        bool offline = env.Offline;
        if (offline) WaitForService("welcome", Pane);
        // Opened for a repair from a working install: let the user go back without changing anything.
        if (WsmRoot.RuntimeReady) Foot("Back to WSM", () => { App.Main!.ShowShell("Settings"); return Task.CompletedTask; });
        Foot("Continue", () => Go("runtime"), true, offline);
    }

    // ---------- resources ----------
    async Task Runtime()
    {
        if (res == null) { var r0 = await Api.Get("/api/settings/resources"); if (r0.Json.I("cpus") > 0) res = r0.Json; }
        var r = res;
        if (r != null && choiceMib == 0) { choiceMib = r.I("memory_mib"); choiceCpus = r.I("cpus"); }
        H("Choose resources");
        Lede("How much of this PC macOS may use. The defaults suit most Mac apps, and you can change them later in Settings.");
        if (r == null)
            Pane.Children.Add(Fine("Memory and CPU choices aren't available right now. Setup uses the defaults: 5 GB of memory and 4 CPU cores."));
        else
        {
            int maxMib = r.I("max_mib"), maxCpus = r.I("max_cpus"), curMib = r.I("memory_mib"), curCpus = r.I("cpus");
            var mem = MemChoices.Where(m => m.Mib <= maxMib || m.Mib == curMib).ToList();
            if (!mem.Any(m => m.Mib == curMib)) mem.Add((curMib, "Current"));
            var cpu = CpuChoices.Where(c => c.Cpus <= maxCpus || c.Cpus == curCpus).ToList();
            if (!cpu.Any(c => c.Cpus == curCpus)) cpu.Add((curCpus, "Current"));
            Pane.Children.Add(Choices("Memory",
                "macOS reserves this much only while it runs. When it is resting or shut down, Windows gets it back. 5 GB is enough for Safari, Notes and most apps. Choose 8 GB or more for Xcode, video or design tools.",
                mem.OrderBy(m => m.Mib).Select(m => (m.Mib, Fmt.GbMib(m.Mib), m.Note)), choiceMib, v => choiceMib = v));
            Pane.Children.Add(Choices("CPU cores",
                "How many cores macOS can use at once. More cores speed up builds and exports but leave Windows less while they run. 4 is enough for most apps.",
                cpu.OrderBy(c => c.Cpus).Select(c => (c.Cpus, $"{c.Cpus} cores", c.Note)), choiceCpus, v => choiceCpus = v));
            var hostMib = r.I("host_mib");
            Pane.Children.Add(Fine($"This PC has {Fmt.GbMib(hostMib)} of memory and {r.I("host_cpus")} logical cores." +
                (hostMib <= 8192 ? " With this little memory, keep macOS at 4 or 5 GB so Windows stays responsive." : "")));
        }
        var mode = new Grid { Padding = new Thickness(16), CornerRadius = new CornerRadius(8), BorderThickness = new Thickness(1), ColumnSpacing = 12,
            Background = Brush("CardBackgroundFillColorDefaultBrush"), BorderBrush = Brush("CardStrokeColorDefaultBrush") };
        mode.ColumnDefinitions.Add(new ColumnDefinition()); mode.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        mode.Children.Add(new StackPanel { Spacing = 2, Children = { new TextBlock { Text = "Full compatibility", FontWeight = FontWeights.SemiBold },
            Fine("Runs every macOS framework and service, so the widest range of apps works. A lightweight mode is planned.") } });
        var tag = new Border { Style = (Style)Application.Current.Resources["Tag"], Child = new TextBlock { Text = "Selected" } };
        Grid.SetColumn(tag, 1); mode.Children.Add(tag);
        Pane.Children.Add(mode);
        Foot("Back", () => Go("welcome"));
        Foot("Continue", () => Go("review"), true);
    }

    static StackPanel Choices(string title, string desc, IEnumerable<(int Value, string Text, string Note)> opts, int current, Action<int> set)
    {
        var group = new RadioButtons { MaxColumns = 4 };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(group, title);
        foreach (var (v, text, note) in opts)
        {
            var rb = new RadioButton { Tag = v, MinWidth = 140, Content = new StackPanel { Children = {
                new TextBlock { Text = text, FontWeight = FontWeights.SemiBold },
                new TextBlock { Text = note.Length > 0 ? note : " ", Style = (Style)Application.Current.Resources["Note"] } } } };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(rb, note.Length > 0 ? $"{text}, {note}" : text);
            group.Items.Add(rb);
            if (v == current) group.SelectedItem = rb;
        }
        group.SelectionChanged += (_, _) => { if (group.SelectedItem is RadioButton { Tag: int v }) set(v); };
        return new StackPanel { Spacing = 6, Children = {
            new TextBlock { Text = title, Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"] },
            new TextBlock { Text = desc, TextWrapping = TextWrapping.Wrap, Style = (Style)Application.Current.Resources["Note"] },
            group } };
    }

    // ---------- review ----------
    async Task Review()
    {
        if (env == null || env.Offline) env = await Api.Get("/api/setup/plan");
        var e = E;
        bool reuse = e.B("reuse_installer");
        double need = e.D("disk_needed_bytes", 40e9), free = e.D("free_bytes", -1);
        bool lowSpace = free >= 0 && free < need;
        bool whpxUnavailable = e.Bn("whpx_ready") == false;
        string drive = e.S("drive") is { Length: > 0 } d ? d : "the drive";
        var kinds = new Dictionary<string, string> { ["nvme"] = "NVMe SSD (fast)", ["ssd"] = "SSD (fast)", ["hdd"] = "Hard disk (slow)", ["usb"] = "USB drive (slow)" };
        var driveKind = e.S("drive_kind") ?? "";

        H("Review and install");
        Lede(reuse ? "Everything needed is already on this PC, so nothing will be downloaded." : "WSM downloads macOS directly from Apple.");
        var facts = new Grid { ColumnSpacing = 24, RowSpacing = 8, Padding = new Thickness(16), CornerRadius = new CornerRadius(8), BorderThickness = new Thickness(1),
            Background = Brush("CardBackgroundFillColorDefaultBrush"), BorderBrush = Brush("CardStrokeColorDefaultBrush") };
        facts.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto }); facts.ColumnDefinitions.Add(new ColumnDefinition());
        void Fact(string k, string v)
        {
            facts.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            var kt = new TextBlock { Text = k, Foreground = Brush("TextFillColorSecondaryBrush") };
            var vt = new TextBlock { Text = v, TextWrapping = TextWrapping.Wrap, IsTextSelectionEnabled = true };
            Grid.SetRow(kt, facts.RowDefinitions.Count - 1); Grid.SetRow(vt, facts.RowDefinitions.Count - 1); Grid.SetColumn(vt, 1);
            facts.Children.Add(kt); facts.Children.Add(vt);
        }
        Fact("Runtime", e.S("macos_name") ?? "macOS Tahoe");
        Fact("Download", reuse ? "Nothing" : Gb(e.D("download_bytes")));
        Fact("Space needed", $"About {Gb(need)} on {drive} during setup, about 20 GB afterwards");
        Fact("Free space", free > 0 ? Gb(free) : "–");
        if (kinds.TryGetValue(driveKind, out var dk)) Fact("Drive", dk);
        Fact("Storage folder", e.S("storage_path") ?? e.S("drive") ?? "Default location");
        if (choiceMib > 0) Fact("Resources", $"{Fmt.GbMib(choiceMib)} memory, {choiceCpus} CPU cores");
        Fact("Time", $"About {Fmt.Minutes(e.I("minutes", 45))}. Keep the PC plugged in and awake.");
        Pane.Children.Add(facts);

        var alerts = new StackPanel { Spacing = 8 };
        var choose = new Button { Content = "Choose storage location" };
        choose.Click += async (_, _) =>
        {
            choose.IsEnabled = false;
            var r = await Api.Post("/api/setup/storage", "", Api.Dialog);
            if (r.Ok) { env = null; await Go("review"); return; }
            choose.IsEnabled = true;
            if (r.Offline) Notice(InfoBarSeverity.Error, "Couldn't change the storage location", Wsm.Waiting, alerts);
            else if (r.Error is { } err)
            {
                foreach (var old in alerts.Children.OfType<InfoBar>().Where(x => (string?)x.Tag == "storage").ToList()) alerts.Children.Remove(old);
                Notice(InfoBarSeverity.Error, "Couldn't change the storage location", err, alerts).Tag = "storage";
            }
        };
        Pane.Children.Add(choose);
        Pane.Children.Add(alerts);
        if (driveKind is "hdd" or "usb")
        {
            var what = driveKind == "usb" ? "a USB drive" : "a hard disk";
            var fast = e.S("fast_drive");
            Notice(InfoBarSeverity.Warning, $"{e.S("drive") ?? "This drive"} is {what}",
                "Setup takes about twice as long on it, and Mac apps open noticeably slower afterwards." +
                (!string.IsNullOrEmpty(fast)
                    ? $" {fast} is {(e.S("fast_drive_kind") == "nvme" ? "an NVMe SSD" : "an SSD")} with {Gb(e.D("fast_drive_free"))} free. Choose a folder there with \"Choose storage location\" for the fastest setup."
                    : " An SSD with enough free space makes setup and macOS much faster."), alerts);
        }
        if (e.B("emulated"))
            Notice(InfoBarSeverity.Warning, "This PC has an ARM processor", "Windows can't run Intel macOS directly on it, so WSM emulates the processor. Setup takes several hours and apps run several times slower than on an Intel or AMD PC.", alerts);
        if (whpxUnavailable)
            Notice(InfoBarSeverity.Error, "Windows Hypervisor Platform is not available", e.S("whpx_problem") is { Length: > 0 } wp ? wp
                : "Turn it on in Windows Features and restart Windows. If it still does not work, check virtualization in BIOS/UEFI and make sure the Windows hypervisor can start.", alerts);
        if (lowSpace)
            Notice(InfoBarSeverity.Error, $"Not enough free space on {drive}", $"Setup needs about {Gb(need)} and {Gb(free)} is free. Free some space or choose another storage location.", alerts);
        if (env is { Offline: true }) WaitForService("review", alerts);

        var license = new RichTextBlock { TextWrapping = TextWrapping.Wrap, Foreground = Brush("TextFillColorSecondaryBrush") };
        var p = new Paragraph();
        p.Inlines.Add(new Run { Text = "By selecting Install you agree to Apple's " });
        var link = new Hyperlink { NavigateUri = new Uri("https://www.apple.com/legal/sla/") };
        link.Inlines.Add(new Run { Text = "macOS Software License Agreement" });
        p.Inlines.Add(link);
        p.Inlines.Add(new Run { Text = ". WSM downloads macOS directly from Apple and never redistributes it. You can use your PC normally during setup." });
        license.Blocks.Add(p);
        Pane.Children.Add(license);

        Foot("Back", () => Go("runtime"));
        if (whpxUnavailable) Foot("Check again", async () => { env = null; await Go("review"); });
        Button? install = null;
        install = Foot("Install macOS", async () => { install!.IsEnabled = false; await StartInstall(install, alerts); }, true, lowSpace || whpxUnavailable || env is { Offline: true });
    }

    async Task StartInstall(Button install, Panel alerts)
    {
        resWarn = "";
        if (res != null && choiceMib > 0 && (choiceMib != res.I("memory_mib") || choiceCpus != res.I("cpus")))
        {
            var set = await Api.Post("/api/settings/resources", $"{choiceCpus} {choiceMib}");
            if (set.Ok) { res["memory_mib"] = choiceMib; res["cpus"] = choiceCpus; }
            else resWarn = "Your memory and CPU choice couldn't be saved, so setup uses the current values. Change them later in Settings.";
        }
        var r = await Api.Post("/api/setup/begin", new JsonObject { ["runtime"] = "full", ["license_accepted"] = true });
        if (r.Offline || !r.Ok)
        {
            install.IsEnabled = true;
            Notice(InfoBarSeverity.Error, "Setup didn't start", r.Offline ? Wsm.Waiting : r.Error ?? "Setup couldn't start.", alerts);
            return;
        }
        SetStart(DateTime.UtcNow);
        await Go("install");
    }

    void SetStart(DateTime? t)
    {
        startedAt = t;
        Store.Set("setup-start", t is { } v ? JsonValue.Create(new DateTimeOffset(v).ToUnixTimeMilliseconds()) : null);
    }

    // ---------- install ----------
    void Install()
    {
        H("Setting up macOS");
        Lede("You can close this window. Setup carries on in the background, and this page picks up where it is when you open it again.");
        var card = new StackPanel { Spacing = 8, Padding = new Thickness(16), CornerRadius = new CornerRadius(8), BorderThickness = new Thickness(1),
            Background = Brush("CardBackgroundFillColorDefaultBrush"), BorderBrush = Brush("CardStrokeColorDefaultBrush") };
        var top = new Grid();
        top.ColumnDefinitions.Add(new ColumnDefinition()); top.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        stageTitle = new TextBlock { Text = "Starting", Style = (Style)Application.Current.Resources["SubtitleTextBlockStyle"], TextWrapping = TextWrapping.Wrap };
        pct = new TextBlock { VerticalAlignment = VerticalAlignment.Center, Foreground = Brush("TextFillColorSecondaryBrush") };
        Grid.SetColumn(pct, 1);
        top.Children.Add(stageTitle); top.Children.Add(pct);
        bar = new ProgressBar { IsIndeterminate = true, Maximum = 100 };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(bar, "Overall progress");
        detail = new TextBlock { TextWrapping = TextWrapping.Wrap };
        meta = Fine("");
        card.Children.Add(top); card.Children.Add(bar); card.Children.Add(detail); card.Children.Add(meta);
        Pane.Children.Add(card);

        var list = new StackPanel { Spacing = 10, Margin = new Thickness(4, 4, 0, 0) };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(list, "Setup stages");
        phaseRows.Clear();
        foreach (var (name, _) in Phases)
        {
            var g = new Grid { ColumnSpacing = 12 };
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(20) });
            g.ColumnDefinitions.Add(new ColumnDefinition());
            g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            var mark = new FontIcon { Glyph = "\uEA3A", FontSize = 14, Foreground = Brush("TextFillColorTertiaryBrush") };
            var ring = new ProgressRing { Width = 16, Height = 16, IsActive = false, Visibility = Visibility.Collapsed };
            var nm = new TextBlock { Text = name, VerticalAlignment = VerticalAlignment.Center };
            var when = new TextBlock { Style = (Style)Application.Current.Resources["Note"], VerticalAlignment = VerticalAlignment.Center };
            Grid.SetColumn(nm, 1); Grid.SetColumn(when, 2);
            g.Children.Add(mark); g.Children.Add(ring); g.Children.Add(nm); g.Children.Add(when);
            list.Children.Add(g);
            phaseRows.Add((mark, ring, nm, when));
        }
        Pane.Children.Add(list);
        errArea = new StackPanel { Spacing = 8 };
        Pane.Children.Add(errArea);
        if (resWarn.Length > 0) Notice(InfoBarSeverity.Warning, "Using default resources", resWarn, errArea);
        failures = 0; idleCount = 0; sawActive = false;
        if (startedAt == null && Store.Get("setup-start") is JsonValue v && v.TryGetValue(out long ms) && ms > 0)
            startedAt = DateTimeOffset.FromUnixTimeMilliseconds(ms).UtcDateTime;
        _ = Poll(gen);
    }

    static int StageFromPercent(double p) => p < 3 ? 0 : p < 40 ? 1 : p < 93 ? 2 : p < 97 ? 3 : 4;

    string Elapsed()
    {
        if (startedAt is not { } t) return "";
        var s = (long)Math.Max(0, (DateTime.UtcNow - t).TotalSeconds);
        return $"{s / 3600}:{s / 60 % 60:00}:{s % 60:00}";
    }

    void RenderProgress(JsonNode? s)
    {
        if (bar == null) return;
        var state = s.S("state") ?? "";
        int cur = Array.FindIndex(Phases, p => p.States.Contains(state));
        if (cur < 0) cur = StageFromPercent(s.D("percent"));
        bool failed = state == "failed", ready = state == "ready";
        if (failed) cur = Math.Max(0, Array.FindIndex(Phases, p => p.States.Contains(lastState ?? "")));
        for (int i = 0; i < phaseRows.Count; ++i)
        {
            var (mark, ring, name, when) = phaseRows[i];
            bool done = ready || i < cur, now = !ready && !failed && i == cur, bad = failed && i == cur;
            ring.IsActive = now; ring.Visibility = now ? Visibility.Visible : Visibility.Collapsed;
            mark.Visibility = now ? Visibility.Collapsed : Visibility.Visible;
            mark.Glyph = done ? "\uE73E" : bad ? "\uE711" : "\uEA3A";
            mark.Foreground = Brush(done ? "SystemFillColorSuccessBrush" : bad ? "SystemFillColorCriticalBrush" : "TextFillColorTertiaryBrush");
            name.FontWeight = now ? FontWeights.SemiBold : FontWeights.Normal;
            name.Foreground = Brush(done || now || bad ? "TextFillColorPrimaryBrush" : "TextFillColorSecondaryBrush");
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(name, Phases[i].Name + (done ? ", done" : now ? ", in progress" : bad ? ", stopped" : ""));
            when.Text = i == 1 && E.B("reuse_installer") && cur > 1 ? "Already on this PC" : "";
        }
        // The daemon's percent is honest for installing and first start. Downloading and copying report per-file or
        // time-estimated progress, so show a moving bar and the stage instead.
        bool indeterminate = Indeterminate.Contains(state);
        var percent = Math.Clamp(Math.Round(s.D("percent")), 0, 100);
        bar.IsIndeterminate = indeterminate && !failed;
        bar.ShowError = failed;
        bar.Value = percent;
        pct!.Text = failed ? "Stopped" : indeterminate ? $"Step {cur + 1} of {Phases.Length}" : $"{percent}%";
        stageTitle!.Text = failed ? Phases[cur].Name : s.S("title") is { Length: > 0 } t ? t : Phases[cur].Name;
        detail!.Text = failed ? "" : s.S("detail") ?? "";
        var est = E.I("minutes") > 0 ? $"About {Fmt.Minutes(E.I("minutes"))} in total on this PC." : "";
        var el = Elapsed();
        meta!.Text = failed ? "" : string.Join("  ·  ", new[] { est, el.Length > 0 ? $"Elapsed {el}" : "" }.Where(x => x.Length > 0));
    }

    // Polls every 2 s until setup is ready or failed. Never stops on a network error: the daemon can restart during setup.
    async Task Poll(int g)
    {
        while (g == gen && step == "install")
        {
            var r = await Api.Get("/api/setup/progress");
            if (g != gen) return;
            var s = r.Json;
            var state = s.S("state");
            if (r.Offline || string.IsNullOrEmpty(state))
            {
                if (++failures >= 3 && connNote == null)
                    connNote = Notice(InfoBarSeverity.Warning, "Lost contact with WSM", "Setup may still be running. This page keeps trying.", errArea!);
                await Task.Delay(3000);
                continue;
            }
            failures = 0;
            if (connNote != null) { errArea!.Children.Remove(connNote); connNote = null; }
            if (state == "failed") { RenderProgress(s); ShowFailure(s.S("error")); return; }
            if (state == "ready") { RenderProgress(s); await Task.Delay(500); if (g == gen) await Go("done"); return; }
            if (state == "idle")
            {
                // Right after pressing Install that is a moment's lag; later it means the service restarted or setup was cancelled.
                if (++idleCount >= 4 && idleNote == null)
                {
                    idleNote = Notice(InfoBarSeverity.Warning, "WSM reports no setup in progress",
                        sawActive ? "The background service may have restarted. Your progress is kept if setup can continue." : "", errArea!);
                    var again = new Button { Content = "Review and start again" };
                    again.Click += async (_, _) => await Go("review");
                    idleNote.ActionButton = again;
                }
                await Task.Delay(2000);
                continue;
            }
            if (idleNote != null) { errArea!.Children.Remove(idleNote); idleNote = null; }
            idleCount = 0; sawActive = true; lastState = state;
            RenderProgress(s);
            await Task.Delay(2000);
        }
    }

    void ShowFailure(string? error)
    {
        errArea!.Children.Clear();
        connNote = idleNote = null;
        Notice(InfoBarSeverity.Error, "Setup stopped", string.IsNullOrEmpty(error) ? "Setup stopped without a message." : error, errArea);
        var logPath = Path.Combine(WsmRoot.Path, "logs", "provision.log");
        var note = Fine("Include this log, or a saved diagnostic report, when you report a problem. Reports have your user name and file paths removed.");
        errArea.Children.Add(new StackPanel { Spacing = 4, Padding = new Thickness(16), CornerRadius = new CornerRadius(8), BorderThickness = new Thickness(1),
            Background = Brush("CardBackgroundFillColorDefaultBrush"), BorderBrush = Brush("CardStrokeColorDefaultBrush"), Children = {
                new TextBlock { Text = "Log file", FontWeight = FontWeights.SemiBold },
                new TextBlock { Text = logPath, IsTextSelectionEnabled = true, TextWrapping = TextWrapping.Wrap, FontFamily = new FontFamily("Cascadia Mono, Consolas") },
                note } });
        Bar.Children.Clear();
        Button? save = null;
        save = Foot("Save diagnostic report", async () =>
        {
            save!.IsEnabled = false;
            var r = await Api.Post("/api/diagnostics/export", "", Api.Slow);
            note.Text = r.Ok && r.Json.S("path") is { } p ? "Report saved to " + p : "Couldn't save the report.";
            save.IsEnabled = true;
        });
        Foot("Try again", async () =>
        {
            errArea.Children.Clear(); Bar.Children.Clear();
            failures = 0; idleCount = 0;
            var r = await Api.Post("/api/setup/begin", new JsonObject { ["runtime"] = "full", ["license_accepted"] = true, ["retry"] = true });
            if (r.Offline || !r.Ok) { ShowFailure(r.Offline ? Wsm.Waiting : r.Error ?? "Setup couldn't start again."); return; }
            SetStart(DateTime.UtcNow);
            gen++;
            _ = Poll(gen);
        }, true);
    }

    // ---------- done ----------
    void Done()
    {
        SetStart(null);
        Pane.Children.Add(new FontIcon { Glyph = "\uE930", FontSize = 48, HorizontalAlignment = HorizontalAlignment.Left, Foreground = Brush("SystemFillColorSuccessBrush") });
        H("macOS is ready");
        Lede("The runtime is installed and WSM is set up. Install your first Mac app by choosing a .dmg, .pkg or .zip file in WSM, by dropping it on the WSM window, or by double-clicking it in File Explorer.");
        Points(
            ("\uE71D", "Safari and the App Store are already listed", "Add them from the library. Apps you download in the App Store join the library by themselves."),
            ("\uE713", "Resources and startup are in Settings", "Change memory, CPU cores and whether WSM starts with Windows at any time."));
        Foot("Open WSM", () => { App.Main!.ShowShell(); return Task.CompletedTask; }, true);
    }
}
