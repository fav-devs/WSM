using Microsoft.UI.Input;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using WsmManager.Pages;
namespace WsmManager;

public sealed partial class MainWindow : Window
{
    // The six pages of the navigation pane (NavMap.Pages: same order, tags and titles) and the page class of each.
    // Each holds sections that used to be pages; NavMap.Resolve takes the old tags and titles to the right section.
    public static readonly (string Tag, string Title, Type Page)[] PageList =
        NavMap.Pages.Select(p => (p.Tag, p.Title, HostPage(p.Tag))).ToArray();
    static Type HostPage(string tag) => tag switch
    {
        "Apps" => typeof(AppsPage), "Mac" => typeof(MacPage), "Resources" => typeof(ResourcesPage),
        "FilesNetwork" => typeof(FilesNetworkPage), "DevicesNotifications" => typeof(DevicesNotificationsPage),
        "Settings" => typeof(SettingsPage),
        _ => throw new ArgumentException($"no page for {tag}"),
    };
    // Title-bar search: settings by name, each with the page and section that holds it ("Page/section", NavMap.Resolve).
    static readonly (string Label, string To)[] SearchIndex =
    {
        ("wsm.toml", "Settings/configuration"), ("Export settings", "Settings/configuration"), ("Import settings", "Settings/configuration"), ("Apply a configuration file", "Settings/configuration"),
        ("Install app", "Apps/apps"), ("System Apps", "Apps/apps"), ("Open Mac desktop", "Mac/desktop"), ("Monitor", "Mac/desktop"), ("Scaling", "Mac/desktop"),
        ("Window style", "Mac/desktop"), ("Picture sharpness", "Mac/desktop"), ("Hide the Windows cursor", "Mac/desktop"), ("Match the window's resolution", "Mac/desktop"),
        ("Use Ctrl as Command", "Mac/desktop"), ("Send system keys to the Mac", "Mac/desktop"), ("Open or close the desktop shortcut", "Mac/desktop"),
        ("Release keyboard and mouse", "Mac/desktop"), ("WSM Mac folder", "FilesNetwork/files"), ("File provider", "FilesNetwork/files"), ("Windows drives in macOS", "FilesNetwork/files"),
        ("Show in Finder", "FilesNetwork/files"), ("SSH into macOS", "Apps/developer"), ("Open Windows Terminal", "Apps/developer"), ("Xcode", "Apps/developer"), ("Command Line Tools", "Apps/developer"),
        ("iOS Simulators", "Apps/developer"), ("Code signing identities", "Apps/developer"), ("Share of this PC", "Resources/performance"), ("CPU limit", "Resources/performance"),
        ("Keyboard shortcuts", "Settings/general"), ("Quick launcher", "Settings/general"), ("Show or hide all Mac windows", "Settings/general"), ("Pause or resume macOS", "Settings/general"),
        ("Taskbar previews", "Settings/general"), ("Sharper Mac windows", "Settings/general"), ("Microphone", "DevicesNotifications/devices"),
        ("Restore points", "Mac/snapshots"), ("Clones", "Mac/snapshots"), ("Create a restore point", "Mac/snapshots"), ("Backup folder", "Mac/snapshots"),
        ("Import a backup", "Mac/snapshots"), ("Active Mac", "Mac/snapshots"), ("NAT", "FilesNetwork/network"), ("LAN address", "FilesNetwork/network"), ("Bridged network", "FilesNetwork/network"),
        ("Port forwards", "FilesNetwork/network"), ("Test connection", "FilesNetwork/network"), ("Mac IP address", "FilesNetwork/network"), ("Memory and CPU cores", "Resources/performance"), ("Sleep when idle", "Resources/performance"),
        ("Resource profiles", "Resources/performance"), ("Start with Windows", "Settings/general"), ("Mac app size", "Settings/general"), ("Free up space", "Resources/storage"), ("Disk space", "Resources/storage"),
        ("Graphics card for macOS", "Settings/general"), ("Mac notifications", "DevicesNotifications/notifications"), ("Do not disturb", "DevicesNotifications/notifications"),
        ("Notification preview", "DevicesNotifications/notifications"), ("Test notification", "DevicesNotifications/notifications"), ("Per-app notification rules", "DevicesNotifications/notifications"),
        ("Open links in Windows", "FilesNetwork/links"), ("Default browser", "FilesNetwork/links"), ("Link rules", "FilesNetwork/links"),
        ("Extra Mac displays", "DevicesNotifications/devices"), ("USB devices", "DevicesNotifications/devices"), ("Camera", "DevicesNotifications/devices"), ("Clipboard", "FilesNetwork/files"), ("Drag and drop", "FilesNetwork/files"), ("Full session", "Mac/desktop"), ("Check for updates", "Settings/general"), ("Install updates automatically", "Settings/general"),
        ("Mac apps", "Mac/running"), ("WSM Companion", "Settings/mac"),
        ("Send Mac notifications to Windows", "Settings/mac"), ("Notification content", "Settings/mac"), ("Mac apps on the taskbar", "Settings/mac"),
        ("Check WSM on the Mac", "Settings/mac"), ("System Integrity Protection", "Settings/mac"), ("SIP", "Settings/mac"), ("Visual effects", "Settings/mac"), ("Liquid Glass", "Settings/mac"), ("Transparency", "Settings/mac"), ("Restart WSM helpers", "Settings/mac"), ("Log out and go back to Windows apps", "Settings/mac"), ("Quit a Mac app", "Mac/running"), ("Hide a Mac app", "Mac/running"), ("Menu-bar apps", "Mac/running"),
        ("WSM Companion", "Mac/running"), ("Recent requests from the Mac", "Mac/running"), ("WSM tools in macOS", "Settings/general"),
        ("Adaptive memory", "Resources/memory"), ("Give memory back to Windows", "Resources/memory"), ("Most memory macOS may use", "Resources/memory"),
        ("Memory ceiling", "Resources/memory"), ("Check memory release", "Resources/memory"), ("Room to spare", "Resources/memory"), ("Giving back speed", "Resources/memory"),
        ("Runtime password", "Settings/general"), ("Save logs", "Settings/general"), ("Bug report details", "Settings/general"), ("Repair the runtime", "Settings/general"),
    };
    // Where a search hit lands, in words: "Mac › Running on the Mac", "Settings › Mac settings", "Apps".
    static string Where(string to)
    {
        if (NavMap.Resolve(to) is not { } t) return to;
        var page = NavMap.Title(t.Tag);
        if (t.Section == null) return page;
        var label = NavMap.Moved.Where(m => m.Tag == t.Tag && m.Section == t.Section).Select(m => m.OldTitle)
            .Concat(NavMap.Added.Where(a => a.Tag == t.Tag && a.Section == t.Section).Select(a => a.Label)).FirstOrDefault() ?? t.Section;
        return label == page ? page : $"{page} › {label}";
    }

    readonly DispatcherTimer runtimeTimer = new() { Interval = TimeSpan.FromSeconds(2.5) };
    readonly DispatcherTimer hostTimer = new() { Interval = TimeSpan.FromSeconds(5) };
    readonly DispatcherTimer appsTimer = new() { Interval = TimeSpan.FromSeconds(10) };
    readonly DispatcherTimer toastTimer = new();
    bool polling;
    // The tag of the page shown (NavMap.Pages: "Apps", "Mac", ...), not the section.
    public string CurrentTag { get; private set; } = "";
    public Page? CurrentPage => PageFrame.Content as Page;
    // A section of the page shown (e.g. Section<Sections.NetworkSection>() after Navigate("FilesNetwork/network")).
    public T? Section<T>() where T : class => (PageFrame.Content as SectionPage)?.Find<T>();
    bool storageChecked;

    // startPage: anything NavMap.Resolve takes (StartOptions.PageTag): a page or a former page, "Page/section"; null or
    // unknown opens Apps.
    public MainWindow(string? startPage, bool openSetup)
    {
        InitializeComponent();
        Title = "WSM";
        SystemBackdrop = new MicaBackdrop();
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(TitleBar);
        AppWindow.TitleBar.PreferredHeightOption = TitleBarHeightOption.Tall;
        try { AppWindow.SetIcon(Path.Combine(AppContext.BaseDirectory, "Assets", "wsm.ico")); } catch { }
        Root.Loaded += (_, _) => { ApplyScale(); Root.XamlRoot.Changed += (_, _) => ApplyScale(); };

        // The Manager owns WSM: the lifecycle host starts wsmd when it doesn't answer, and every page reads its state.
        Lifecycle.Init();
        Lifecycle.Poll = () => DispatcherQueue.TryEnqueue(() => _ = PollRuntime());
        Lifecycle.Changed += RenderRuntime;
        Lifecycle.Recovered += OnRecovered;
        // wsmd pushes its state (GET /api/events): applied on the UI thread like a poll's answer. When the stream opens
        // or goes quiet, poll now and set the timer's pace (it polls status only while the stream isn't live).
        Lifecycle.Events.State += n => DispatcherQueue.TryEnqueue(() => Wsm.ApplyState(n));
        Lifecycle.Events.Ping += age => DispatcherQueue.TryEnqueue(() => Lifecycle.ObservePing(age));
        Lifecycle.Events.LiveChanged += () => DispatcherQueue.TryEnqueue(() => { if (!Lifecycle.Streaming) Lifecycle.Nudge(); SetPollPace(); });
        Lifecycle.Events.Start();

        runtimeTimer.Tick += async (_, _) => await PollRuntime();
        hostTimer.Tick += async (_, _) => await Wsm.RefreshHostAsync();
        appsTimer.Tick += async (_, _) => { await Wsm.RefreshAppsAsync(); await RefreshRunningCount(); };
        toastTimer.Tick += (_, _) => { toastTimer.Stop(); ToastBar.IsOpen = false; };
        Wsm.Changed += RenderRuntime;
        Wsm.AppsChanged += RenderRuntime;
        Profiles.Changed += RenderRuntime;
        Desk.Changed += RenderRuntime;
        Closed += (_, _) => { runtimeTimer.Stop(); hostTimer.Stop(); appsTimer.Stop(); Lifecycle.Events.Stop(); };
        // A page that fails to load (its XAML, its constructor) is reported, not left as a blank frame.
        PageFrame.NavigationFailed += (_, e) => { e.Handled = true; Diag.Error($"Couldn't show {e.SourcePageType?.Name}", e.Exception); };

        BuildNavChildren();
        var tag = StartOptions.PageTag(startPage) ?? NavMap.Default;
        // --isolate with --page Tag/section: that page makes only that section (SectionPage.Only).
        if (App.Options.Isolate && NavMap.Resolve(startPage) is { Section: { } only } to && PageList.FirstOrDefault(p => p.Tag == to.Tag).Page is { } isolated)
            SectionPage.Only = (isolated, only);
        if (openSetup || !WsmRoot.RuntimeReady) _ = StartAsync(tag, checkSetup: !openSetup);
        else ShowShell(tag);
    }

    // Without runtime-ready.json: setup may have finished under another WSM root, so ask wsmd before showing the wizard.
    async Task StartAsync(string tag, bool checkSetup)
    {
        if (checkSetup && (await Api.Get("/api/setup/progress")).Json.S("state") == "ready") { ShowShell(tag); return; }
        ShowSetup();
    }

    // 900 x 600 effective pixels at least, at the window's current scale; 1100 x 720 at first.
    bool sized;
    void ApplyScale()
    {
        var s = Root.XamlRoot?.RasterizationScale ?? 1.0;
        if (AppWindow.Presenter is OverlappedPresenter p) { p.PreferredMinimumWidth = (int)(900 * s); p.PreferredMinimumHeight = (int)(600 * s); }
        if (!sized) { sized = true; AppWindow.Resize(new Windows.Graphics.SizeInt32((int)(1100 * s), (int)(720 * s))); }
        UpdateDragRegions();
    }

    // The title bar drags the window, except the search box: tell Windows where clicks must reach XAML.
    void Search_SizeChanged(object s, SizeChangedEventArgs e) => UpdateDragRegions();
    void UpdateDragRegions()
    {
        if (Root.XamlRoot == null) return;
        var scale = Root.XamlRoot.RasterizationScale;
        var rects = new List<Windows.Graphics.RectInt32>();
        foreach (FrameworkElement el in new FrameworkElement[] { StatusChip, Search, PaletteButton })
        {
            if (el.Visibility != Visibility.Visible || el.ActualWidth <= 0) continue;
            var at = el.TransformToVisual(null).TransformPoint(new Windows.Foundation.Point(0, 0));
            rects.Add(new Windows.Graphics.RectInt32((int)Math.Round(at.X * scale), (int)Math.Round(at.Y * scale),
                (int)Math.Round(el.ActualWidth * scale), (int)Math.Round(el.ActualHeight * scale)));
        }
        try { InputNonClientPointerSource.GetForWindowId(AppWindow.Id).SetRegionRects(NonClientRegionKind.Passthrough, rects.ToArray()); } catch { }
    }

    // ---------- shell / setup ----------
    public void ShowSetup()
    {
        runtimeTimer.Stop(); hostTimer.Stop(); appsTimer.Stop();
        Nav.Visibility = Visibility.Collapsed; Search.Visibility = PaletteButton.Visibility = StatusChip.Visibility = Visibility.Collapsed;
        SetupFrame.Visibility = Visibility.Visible;
        TitleText.Text = "Set up WSM";
        UpdateDragRegions();
        SetupFrame.Navigate(typeof(SetupPage));
    }
    public void ShowShell(string tag = NavMap.Default)
    {
        SetupFrame.Visibility = Visibility.Collapsed; SetupFrame.Content = null;
        Nav.Visibility = Visibility.Visible; Search.Visibility = PaletteButton.Visibility = StatusChip.Visibility = Visibility.Visible;
        TitleText.Text = "WSM";
        UpdateDragRegions();
        Navigate(tag);
        runtimeTimer.Start(); hostTimer.Start(); appsTimer.Start();
        Wsm.LoadAppsCache();                                         // the library shows before wsmd first answers
        _ = PollRuntime(); _ = Wsm.RefreshHostAsync(); _ = Wsm.RefreshAppsAsync(); _ = RefreshRunningCount();
        AppActions.Watch();
        if (!storageChecked) { storageChecked = true; _ = CheckStorageAsync(); }
    }

    // The runtime's disk speed matters more than anything else: say it once per run when it is a hard disk.
    static async Task CheckStorageAsync()
    {
        var s = (await Api.Get("/api/system/storage")).Json;
        if (s.B("slow") && s.S("drive") is { Length: > 0 } drive)
            Ui.Toast($"Mac apps are on a hard disk ({drive}), so they'll start slowly. An SSD makes them start in seconds.", InfoBarSeverity.Warning);
    }

    async Task PollRuntime()
    {
        if (polling) return;
        polling = true;
        try
        {
            // The status itself: pushed while the event stream is live, polled otherwise.
            if (!Lifecycle.Streaming) await Wsm.RefreshRuntimeAsync();
            if (Lifecycle.ServiceUp)
            {
                if (Desk.Available != false) await Desk.RefreshAsync();
                await Profiles.RefreshAsync();
            }
        }
        finally { polling = false; }
        SetPollPace();
    }

    // Every second while WSM or macOS is starting or stopping, so the chip follows each stage; slower while wsmd is
    // busy, and while its event stream brings the status (Lifecycle.PollEvery).
    void SetPollPace()
    {
        var every = Lifecycle.PollEvery;
        if (runtimeTimer.Interval != every) runtimeTimer.Interval = every;
    }

    // wsmd answers again (started by the lifecycle host, or after a restart): reload what the pages showed without it.
    void OnRecovered()
    {
        _ = Wsm.RefreshAppsAsync(); _ = Wsm.RefreshHostAsync(); _ = RefreshRunningCount();
        if (SetupFrame.Visibility == Visibility.Visible) return;
        var page = PageFrame.Content as SectionPage;
        if (CurrentTag == "Apps" && page?.CurrentSection != "developer") return;   // the apps grid follows Wsm's events
        // Rebuild the page (its sections load again), keeping the section it was on.
        var section = page?.CurrentSection;
        if (PageFrame.CurrentSourcePageType is Type t && Show(t, CurrentTag ?? t.Name)) PageFrame.BackStack.Clear();
        (PageFrame.Content as SectionPage)?.ShowSection(section);
    }

    // ---------- Running on the Mac: the count beside the Mac item (its Running section sets it while shown) ----------
    async Task RefreshRunningCount()
    {
        if (CurrentTag == "Mac") return;
        var r = await Api.Get("/api/mac/apps");
        if (!r.Offline) SetRunningCount(MacApps.Count(r.Json));
    }
    public void SetRunningCount(int n)
    {
        RunningCount.Value = n;
        RunningCount.Visibility = n > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    // ---------- navigation ----------
    // name: anything NavMap.Resolve takes: a page ("Mac"), a former page's tag or title ("Snapshots", "Running on the
    // Mac"), or "Page/section" ("FilesNetwork/network"). Selects the page's item, shows the page (unless it is shown
    // already) and brings the section into view. Unknown names do nothing.
    public void Navigate(string name)
    {
        if (NavMap.Resolve(name) is not { } to) return;
        // The sidebar item of the section (each page lists its sections under it); a page alone means its first one.
        var parent = Nav.MenuItems.OfType<NavigationViewItem>().FirstOrDefault(n => (string?)n.Tag == to.Tag);
        var item = parent?.MenuItems.OfType<NavigationViewItem>().FirstOrDefault(n => (string?)n.Tag == $"{to.Tag}/{to.Section}")
                   ?? parent?.MenuItems.OfType<NavigationViewItem>().FirstOrDefault() ?? parent;
        if (item != null && !ReferenceEquals(Nav.SelectedItem, item)) Nav.SelectedItem = item;   // Nav_SelectionChanged shows it
        Go(to.Tag, to.Section);
    }
    // Each page lists its sections in the sidebar, under it (the sections of the pages that were merged).
    static readonly Dictionary<string, string> SectionLabel = new() { ["apps"] = "Installed", ["running"] = "Running", ["mac"] = "Mac", ["storage"] = "Disk space" };
    void BuildNavChildren()
    {
        foreach (var page in Nav.MenuItems.OfType<NavigationViewItem>())
        {
            if (page.Tag is not string tag || page.MenuItems.Count > 0) continue;
            var secs = NavMap.Moved.Where(m => m.Tag == tag).Select(m => (m.Section, m.OldTitle))
                .Concat(NavMap.Added.Where(a => a.Tag == tag).Select(a => (a.Section, a.Label)));
            foreach (var (sec, title) in secs)
                page.MenuItems.Add(new NavigationViewItem { Content = SectionLabel.GetValueOrDefault(sec, title), Tag = $"{tag}/{sec}" });
            page.IsExpanded = true;
            page.SelectsOnInvoked = false;     // the page item expands and collapses; its sections are what open
        }
    }
    void Nav_SelectionChanged(NavigationView s, NavigationViewSelectionChangedEventArgs e)
    {
        if (e.SelectedItem is not NavigationViewItem { Tag: string t }) return;
        var slash = t.IndexOf('/');
        if (slash > 0) Go(t[..slash], t[(slash + 1)..]); else Go(t, null);
    }
    void Go(string tag, string? section)
    {
        var p = PageList.FirstOrDefault(x => x.Tag == tag);
        if (p.Page == null) return;
        CurrentTag = tag;
        if (PageFrame.CurrentSourcePageType != p.Page && !Show(p.Page, tag)) return;
        (PageFrame.Content as SectionPage)?.ShowSection(section);
        RenderRuntime();
    }
    // Frame.Navigate with a breadcrumb before it (a native crash in it leaves that as the last line, Diag) and its
    // failures caught and named: an exception, or false (NavigationFailed has logged why).
    bool Show(Type page, string tag)
    {
        Diag.Step($"navigate {tag} ({page.FullName})");
        try
        {
            var before = Diag.Errors.Count;
            if (!PageFrame.Navigate(page))
            {
                if (Diag.Errors.Count == before) Diag.Error($"Couldn't show {tag}: Frame.Navigate({page.Name}) returned false", null);
                return false;
            }
        }
        catch (Exception e) { Diag.Error($"Couldn't show {tag} ({page.FullName})", e); return false; }
        Diag.Step($"navigated {tag}");
        return true;
    }
    // Drag and drop install on every page and section. The Apps section draws its own drop target and marks its drops
    // handled, so they don't reach here; the Developer tab and every other page install through these.
    void PageFrame_DragOver(object s, DragEventArgs e)
    {
        if (!e.DataView.Contains(Windows.ApplicationModel.DataTransfer.StandardDataFormats.StorageItems)) return;
        e.AcceptedOperation = Windows.ApplicationModel.DataTransfer.DataPackageOperation.Copy;
        e.DragUIOverride.Caption = "Install in WSM";
    }
    async void PageFrame_Drop(object s, DragEventArgs e)
    {
        if (!e.DataView.Contains(Windows.ApplicationModel.DataTransfer.StandardDataFormats.StorageItems)) return;
        var items = await e.DataView.GetStorageItemsAsync();
        Navigate("Apps/apps");                                        // the install shows its progress there
        foreach (var item in items)
            if (!string.IsNullOrEmpty(item.Path)) await AppActions.InstallFile(item.Path);
    }

    // The runtime panel shows only while the pane is open; the compact 48 px pane has no room for it.
    void Nav_PaneOpening(NavigationView s, object e) => RuntimePanel.Visibility = Visibility.Visible;
    void Nav_PaneClosing(NavigationView s, NavigationViewPaneClosingEventArgs e) => RuntimePanel.Visibility = Visibility.Collapsed;
    void Nav_DisplayModeChanged(NavigationView s, NavigationViewDisplayModeChangedEventArgs e) => SyncRuntimePanel();
    void Nav_Loaded(object s, RoutedEventArgs e) => SyncRuntimePanel();
    void SyncRuntimePanel() => RuntimePanel.Visibility = Nav.IsPaneOpen ? Visibility.Visible : Visibility.Collapsed;

    // ---------- runtime panel and banner ----------
    void RenderRuntime()
    {
        RenderChip();
        var s = Wsm.Status;
        RtDot.Fill = (Brush)Application.Current.Resources[s.Tone switch
        {
            Tone.Ready => "SystemFillColorSuccessBrush", Tone.Busy => "SystemFillColorCautionBrush",
            Tone.Bad => "SystemFillColorCriticalBrush", _ => "SystemFillColorNeutralBrush",
        }];
        RtLabel.Text = Wsm.StateLabel;
        double ram = Wsm.Vm.D("ram_mb"), used = Wsm.Vm.D("working_set_mb");
        RtMem.Text = used > 0 ? Fmt.Gb(used) : ram > 0 ? $"Up to {Fmt.Gb(ram)}" : "–";
        RtMeter.Value = ram > 0 && used > 0 ? Math.Min(100, Math.Round(used / ram * 100)) : 0;
        var live = Wsm.IsAwake || Wsm.Runtime == "paused";
        var tip = live && Wsm.Vm.D("uptime_ms") > 0 ? $"{Wsm.Status.Text} Up {Fmt.Uptime(Wsm.Vm.D("uptime_ms"))}." : Wsm.Status.Text;
        var p = Profiles.Status;
        if (p.B("enabled"))
        {
            string Name(System.Text.Json.Nodes.JsonNode? n) => Profiles.Names.TryGetValue(n.S("name") ?? "", out var x) ? x : n.S("name") ?? "";
            tip += p.N("active") is System.Text.Json.Nodes.JsonObject a
                ? $"\nProfile: {Name(a)}, {Ui.ProfileText(a)}" + (p.B("restart_pending") ? ", changes at next start" : "")
                : $"\nNext start: {Name(p.N("next_start"))}, {Ui.ProfileText(p.N("next_start"))}";
        }
        ToolTipService.SetToolTip(RuntimePanel, tip);
        var mac = Lifecycle.Mac.Phase;
        var awake = mac is MacPhase.Ready or MacPhase.Starting;
        var toggle = awake ? "Sleep" : "Start macOS";
        RtToggleIcon.Glyph = awake ? "\uE708" : "\uE768";               // moon to rest, play to start or wake
        ToolTipService.SetToolTip(RtToggle, awake ? "Sleep: keeps macOS in memory, wakes in seconds" : mac == MacPhase.Sleeping ? "Wake macOS" : "Start macOS");
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(RtToggle, toggle);
        RtToggle.IsEnabled = Lifecycle.ServiceUp && mac is MacPhase.Ready or MacPhase.Off or MacPhase.Sleeping or MacPhase.NeedsAttention;
        RtStop.IsEnabled = Lifecycle.ServiceUp && mac is MacPhase.Ready or MacPhase.Starting or MacPhase.Sleeping or MacPhase.NeedsAttention;

        var libraryApps = Wsm.Apps.Count(a => !SystemApps.Ids.Contains(a.S("id") ?? ""));
        AppCount.Value = libraryApps;
        AppCount.Visibility = libraryApps > 0 ? Visibility.Visible : Visibility.Collapsed;

        // Banner: WSM starting or not starting, macOS needs attention, a restart for the desktop profile, or the open Mac
        // desktop (not on the Mac page: its Desktop section, always laid out there, says so itself). One at a time.
        BannerProgress.Visibility = BannerLogs.Visibility = Visibility.Collapsed;
        if (Lifecycle.Banner is { } life)
        {
            Banner.Severity = life.Error ? InfoBarSeverity.Error : InfoBarSeverity.Informational;
            Banner.Title = life.Title; Banner.Message = life.Message ?? "";
            BannerProgress.Visibility = life.Progress ? Visibility.Visible : Visibility.Collapsed;
            BannerLogs.Visibility = life.SecondAction == "Open logs" ? Visibility.Visible : Visibility.Collapsed;
            if (bannerKey != life.Title)
            {
                bannerKey = life.Title;
                Banner.ActionButton = LifeButton(life.Action);
            }
            Banner.IsOpen = true;
        }
        else if (Profiles.JobText != null)
        {
            bannerKey = null;
            Banner.Severity = InfoBarSeverity.Informational; Banner.Title = "Restarting macOS with more resources";
            Banner.Message = Profiles.JobText; Banner.ActionButton = null; Banner.IsOpen = true;
        }
        else if (Desk.Active && CurrentTag != "Mac")
        {
            var hk = Desk.State.S("hotkey");
            Banner.Severity = InfoBarSeverity.Success;
            Banner.Title = $"Mac desktop is open on monitor {Desk.State.I("monitor") + 1}";
            Banner.Message = "Mac apps are shown inside the desktop, not in their own windows." + (string.IsNullOrEmpty(hk) ? "" : $" Press {hk} to leave.");
            if (bannerKey != "desk") { bannerKey = "desk"; Banner.ActionButton = null; }
            if (Banner.ActionButton == null)
            {
                var b = new Button { Content = "Back to app windows" };
                b.Click += async (_, _) => await Desk.SendAsync("close");
                Banner.ActionButton = b;
            }
            Banner.IsOpen = true;
        }
        else { Banner.IsOpen = false; Banner.ActionButton = null; bannerKey = null; }
        // The top chip and the runtime panel already say what state macOS is in: the sidebar banner shows only a failure.
        BannerHost.Visibility = Banner.IsOpen && Banner.Severity == InfoBarSeverity.Error ? Visibility.Visible : Visibility.Collapsed;
    }

    async void RtToggle_Click(object s, RoutedEventArgs e) { RtToggle.IsEnabled = false; await Wsm.ToggleSleepAsync(); }
    async void RtStop_Click(object s, RoutedEventArgs e) => await Wsm.ShutDownAsync();

    // ---------- the status chip in the title bar: WSM and macOS as one state ----------
    string? bannerKey;
    void RenderChip()
    {
        var c = Lifecycle.Chip;
        ChipBadge.Set(c.Text, c.Tone, c.Glyph);
        ChipRing.IsActive = c.Spinning;
        ChipRing.Visibility = c.Spinning ? Visibility.Visible : Visibility.Collapsed;
        ToolTipService.SetToolTip(StatusChip, c.Tip);
        // Setting changes on their way (SettingWriter): "Applying…", or saved here and waiting for WSM.
        int applying = Lifecycle.Settings.Applying, queued = Lifecycle.Settings.Queued;
        ApplyingPanel.Visibility = applying + queued > 0 ? Visibility.Visible : Visibility.Collapsed;
        ApplyingRing.IsActive = applying > 0;
        ApplyingText.Text = applying > 0 ? "Applying…" : queued == 1 ? "1 change waits for WSM" : $"{queued} changes wait for WSM";
        ToolTipService.SetToolTip(ApplyingPanel, applying > 0 ? "WSM is slow to answer; the change is sent again until it takes." : "Saved here. WSM applies it as soon as it answers.");
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(StatusChip, $"{c.Text}. {c.Tip}");
        UpdateDragRegions();
    }
    void ChipMenu_Opening(object? s, object e)
    {
        var up = Lifecycle.ServiceUp;
        var mac = Lifecycle.Mac.Phase;
        MiStart.Text = mac == MacPhase.Sleeping ? "Wake macOS" : "Start macOS";
        MiStart.IsEnabled = up && mac is MacPhase.Off or MacPhase.Sleeping or MacPhase.NeedsAttention;
        MiSleep.IsEnabled = up && mac == MacPhase.Ready;
        MiRestart.IsEnabled = up && mac is MacPhase.Ready or MacPhase.Sleeping or MacPhase.NeedsAttention;
        MiStop.IsEnabled = up && mac is MacPhase.Ready or MacPhase.Starting or MacPhase.Sleeping or MacPhase.NeedsAttention;
        MiService.IsEnabled = Lifecycle.Service.Phase != ServicePhase.Starting;
    }
    async void MiStart_Click(object s, RoutedEventArgs e) => await Lifecycle.StartMacAsync();
    async void MiSleep_Click(object s, RoutedEventArgs e) => await Lifecycle.SleepMacAsync();
    async void MiStop_Click(object s, RoutedEventArgs e) => await Lifecycle.StopMacAsync();
    async void MiRestart_Click(object s, RoutedEventArgs e)
    {
        if (await Ui.Confirm("Restart macOS?", "Open Mac apps will close and open again once macOS is back.", "Restart")) await Lifecycle.RestartMacAsync();
    }
    async void MiService_Click(object s, RoutedEventArgs e)
    {
        if (Lifecycle.ServiceUp && !await Ui.Confirm("Restart WSM's background service?", "Mac app windows close for a moment. macOS keeps running.", "Restart")) return;
        Lifecycle.RestartService();
    }
    void MiLogs_Click(object s, RoutedEventArgs e) => Lifecycle.OpenLogs();

    // The banner's one real fix for WSM or macOS (Open logs sits under the message).
    static Button? LifeButton(string? action)
    {
        if (action == null) return null;
        var b = new Button { Content = action, Style = (Style)Application.Current.Resources["AccentButtonStyle"] };
        b.Click += async (_, _) =>
        {
            if (action == "Restart service") Lifecycle.RestartService();
            else if (action == "Restart macOS") await Lifecycle.RestartMacAsync();
        };
        return b;
    }

    public void ShowToast(string message, InfoBarSeverity severity)
    {
        ToastBar.IsOpen = false;
        ToastBar.Severity = severity; ToastBar.Message = message; ToastBar.IsOpen = true;
        toastTimer.Stop();
        toastTimer.Interval = TimeSpan.FromMilliseconds(severity == InfoBarSeverity.Error ? 7000 : 4200);
        toastTimer.Start();
    }

    // ---------- search and command palette ----------
    // Suggestions read "Label · Page › Section"; each remembers where it goes (two entries may share a label).
    List<(string Text, string To)> suggestions = new();
    void Search_TextChanged(AutoSuggestBox s, AutoSuggestBoxTextChangedEventArgs e)
    {
        if (e.Reason != AutoSuggestionBoxTextChangeReason.UserInput) return;
        var q = s.Text.Trim();
        suggestions = q.Length == 0 ? new() : Match(q).Select(x => ($"{x.Label} · {Where(x.To)}", x.To)).Distinct().Take(12).ToList();
        s.ItemsSource = suggestions.Count == 0 ? null : suggestions.Select(x => x.Text).ToList();
    }
    // The pages, the former pages by their old titles (each now a section), then the settings.
    static IEnumerable<(string Label, string To)> Match(string q)
    {
        var terms = q.ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries);
        var pages = PageList.Select(p => (p.Title, p.Tag));
        var former = NavMap.Moved.Where(m => !PageList.Any(p => p.Title == m.OldTitle)).Select(m => (m.OldTitle, $"{m.Tag}/{m.Section}"));
        return pages.Concat(former).Concat(SearchIndex).Where(x => terms.All(t => x.Item1.ToLowerInvariant().Contains(t)));
    }
    void Search_SuggestionChosen(AutoSuggestBox s, AutoSuggestBoxSuggestionChosenEventArgs e)
    {
        var text = (string)e.SelectedItem;
        var hit = suggestions.FirstOrDefault(x => x.Text == text);
        if (hit.To == null) hit.To = Match(text.Split(" · ")[0]).FirstOrDefault().To;
        if (hit.To != null) Navigate(hit.To);
    }
    void Search_QuerySubmitted(AutoSuggestBox s, AutoSuggestBoxQuerySubmittedEventArgs e)
    {
        if (e.ChosenSuggestion != null) return;
        var hit = Match(e.QueryText.Trim()).FirstOrDefault();
        if (hit.To != null) { Navigate(hit.To); s.Text = ""; }
    }
    void Search_Invoked(KeyboardAccelerator s, KeyboardAcceleratorInvokedEventArgs e)
    {
        if (Search.Visibility == Visibility.Visible) { Search.Focus(FocusState.Keyboard); e.Handled = true; }
    }
    async void PaletteButton_Click(object s, RoutedEventArgs e) { if (Nav.Visibility == Visibility.Visible) await Palette.ShowAsync(); }
    async void Palette_Invoked(KeyboardAccelerator s, KeyboardAcceleratorInvokedEventArgs e)
    {
        e.Handled = true;
        if (Nav.Visibility != Visibility.Visible) return;
        await Palette.ShowAsync();
    }
}
