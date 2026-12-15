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
    public static readonly (string Tag, string Title, Type Page)[] PageList =
    {
        ("Library", "Apps", typeof(LibraryPage)), ("Settings", "General", typeof(SettingsPage)),
        ("Running", "Running on the Mac", typeof(RunningPage)), ("Desktop", "Desktop", typeof(DesktopPage)), ("Files", "Files", typeof(FilesPage)), ("Network", "Network", typeof(NetworkPage)),
        ("Snapshots", "Snapshots", typeof(SnapshotsPage)), ("Performance", "Performance", typeof(PerformancePage)), ("Memory", "Memory", typeof(MemoryPage)), ("Memory", "Memory", typeof(MemoryPage)),
        ("MacSettings", "Mac settings", typeof(MacSettingsPage)),
        ("Notifications", "Notifications", typeof(NotificationsPage)), ("Links", "Links", typeof(LinksPage)), ("Devices", "Devices", typeof(DevicesPage)),
        ("Developer", "Developer", typeof(DeveloperPage)), ("Configuration", "Configuration", typeof(ConfigurationPage)),
    };
    // Title-bar search: settings by name, each with the page that holds it.
    static readonly (string Label, string Tag)[] SearchIndex =
    {
        ("wsm.toml", "Configuration"), ("Export settings", "Configuration"), ("Import settings", "Configuration"), ("Apply a configuration file", "Configuration"),
        ("Install app", "Library"), ("System Apps", "Library"), ("Open Mac desktop", "Desktop"), ("Monitor", "Desktop"), ("Scaling", "Desktop"),
        ("Window style", "Desktop"), ("Picture sharpness", "Desktop"), ("Hide the Windows cursor", "Desktop"), ("Match the window's resolution", "Desktop"),
        ("Use Ctrl as Command", "Desktop"), ("Send system keys to the Mac", "Desktop"), ("Open or close the desktop shortcut", "Desktop"),
        ("Release keyboard and mouse", "Desktop"), ("WSM Mac folder", "Files"), ("File provider", "Files"), ("Windows drives in macOS", "Files"),
        ("Show in Finder", "Files"), ("SSH into macOS", "Developer"), ("Open Windows Terminal", "Developer"), ("Xcode", "Developer"), ("Command Line Tools", "Developer"),
        ("iOS Simulators", "Developer"), ("Code signing identities", "Developer"), ("Share of this PC", "Performance"), ("CPU limit", "Performance"),
        ("Keyboard shortcuts", "Settings"), ("Quick launcher", "Settings"), ("Show or hide all Mac windows", "Settings"), ("Pause or resume macOS", "Settings"),
        ("Taskbar previews", "Settings"), ("Sharper Mac windows", "Settings"), ("Microphone", "Devices"),
        ("Restore points", "Snapshots"), ("Clones", "Snapshots"), ("Create a restore point", "Snapshots"), ("Backup folder", "Snapshots"),
        ("Import a backup", "Snapshots"), ("Active Mac", "Snapshots"), ("NAT", "Network"), ("LAN address", "Network"), ("Bridged network", "Network"),
        ("Port forwards", "Network"), ("Test connection", "Network"), ("Mac IP address", "Network"), ("Memory and CPU cores", "Performance"), ("Sleep when idle", "Performance"),
        ("Resource profiles", "Performance"), ("Start with Windows", "Settings"), ("Mac app size", "Settings"), ("Free up space", "Settings"),
        ("Graphics card for macOS", "Settings"), ("Mac notifications", "Notifications"), ("Do not disturb", "Notifications"),
        ("Notification preview", "Notifications"), ("Test notification", "Notifications"), ("Per-app notification rules", "Notifications"),
        ("Open links in Windows", "Links"), ("Default browser", "Links"), ("Link rules", "Links"),
        ("Second Mac display", "Devices"), ("USB devices", "Devices"), ("Camera", "Devices"), ("Clipboard", "Files"), ("Drag and drop", "Files"), ("Full session", "Desktop"), ("Check for updates", "Settings"), ("Install updates automatically", "Settings"),
        ("Mac apps", "Running"), ("Mac settings", "MacSettings"), ("WSM Companion", "MacSettings"),
        ("Send Mac notifications to Windows", "MacSettings"), ("Notification content", "MacSettings"), ("Mac apps on the taskbar", "MacSettings"),
        ("Check WSM on the Mac", "MacSettings"), ("Restart WSM helpers", "MacSettings"), ("Log out and go back to Windows apps", "MacSettings"), ("Quit a Mac app", "Running"), ("Hide a Mac app", "Running"), ("Menu-bar apps", "Running"),
        ("WSM Companion", "Running"), ("Recent requests from the Mac", "Running"), ("WSM tools in macOS", "Settings"),
        ("Adaptive memory", "Memory"), ("Give memory back to Windows", "Memory"), ("Most memory macOS may use", "Memory"),
        ("Memory ceiling", "Memory"), ("Check memory release", "Memory"), ("Room to spare", "Memory"), ("Giving back speed", "Memory"),
        ("Adaptive memory", "Memory"), ("Give memory back to Windows", "Memory"), ("Most memory macOS may use", "Memory"),
        ("Memory ceiling", "Memory"), ("Check memory release", "Memory"), ("Room to spare", "Memory"), ("Giving back speed", "Memory"),
        ("Runtime password", "Settings"), ("Save logs", "Settings"), ("Bug report details", "Settings"), ("Repair the runtime", "Settings"),
    };

    readonly DispatcherTimer runtimeTimer = new() { Interval = TimeSpan.FromSeconds(2.5) };
    readonly DispatcherTimer hostTimer = new() { Interval = TimeSpan.FromSeconds(5) };
    readonly DispatcherTimer appsTimer = new() { Interval = TimeSpan.FromSeconds(10) };
    readonly DispatcherTimer toastTimer = new();
    bool polling;
    public string CurrentTag { get; private set; } = "";
    public Page? CurrentPage => PageFrame.Content as Page;
    bool storageChecked;

    // startPage: a page tag or title (StartOptions.PageTag); null or unknown opens Apps.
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

        runtimeTimer.Tick += async (_, _) => await PollRuntime();
        hostTimer.Tick += async (_, _) => await Wsm.RefreshHostAsync();
        appsTimer.Tick += async (_, _) => { await Wsm.RefreshAppsAsync(); await RefreshRunningCount(); };
        toastTimer.Tick += (_, _) => { toastTimer.Stop(); ToastBar.IsOpen = false; };
        Wsm.Changed += RenderRuntime;
        Wsm.AppsChanged += RenderRuntime;
        Profiles.Changed += RenderRuntime;
        Desk.Changed += RenderRuntime;
        Closed += (_, _) => { runtimeTimer.Stop(); hostTimer.Stop(); appsTimer.Stop(); };

        var tag = StartOptions.PageTag(startPage) ?? "Library";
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
        foreach (FrameworkElement el in new FrameworkElement[] { Search, PaletteButton })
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
        Nav.Visibility = Visibility.Collapsed; Search.Visibility = PaletteButton.Visibility = Visibility.Collapsed;
        SetupFrame.Visibility = Visibility.Visible;
        TitleText.Text = "Set up WSM";
        UpdateDragRegions();
        SetupFrame.Navigate(typeof(SetupPage));
    }
    public void ShowShell(string tag = "Library")
    {
        SetupFrame.Visibility = Visibility.Collapsed; SetupFrame.Content = null;
        Nav.Visibility = Visibility.Visible; Search.Visibility = PaletteButton.Visibility = Visibility.Visible;
        TitleText.Text = "WSM";
        UpdateDragRegions();
        Navigate(tag);
        runtimeTimer.Start(); hostTimer.Start(); appsTimer.Start();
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
            await Wsm.RefreshRuntimeAsync();
            if (Desk.Available != false) await Desk.RefreshAsync();
            await Profiles.RefreshAsync();
        }
        finally { polling = false; }
    }

    // ---------- Running on the Mac: the count beside the item (the page sets it itself while shown) ----------
    async Task RefreshRunningCount()
    {
        if (CurrentTag == "Running") return;
        var r = await Api.Get("/api/mac/apps");
        if (!r.Offline) SetRunningCount(MacApps.Count(r.Json));
    }
    public void SetRunningCount(int n)
    {
        RunningCount.Value = n;
        RunningCount.Visibility = n > 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    // ---------- navigation ----------
    // Selects the page's item, opening its group first so the selection shows.
    public void Navigate(string tag)
    {
        foreach (var o in Nav.MenuItems.Concat(Nav.FooterMenuItems))
        {
            if (o is not NavigationViewItem n) continue;
            if ((string?)n.Tag == tag) { Nav.SelectedItem = n; break; }
            var child = n.MenuItems.OfType<NavigationViewItem>().FirstOrDefault(c => (string?)c.Tag == tag);
            if (child != null) { n.IsExpanded = true; Nav.SelectedItem = child; break; }
        }
        Go(tag);
    }
    void Nav_SelectionChanged(NavigationView s, NavigationViewSelectionChangedEventArgs e)
    {
        if (e.SelectedItem is NavigationViewItem i && i.Tag is string t) Go(t);
    }
    void Go(string tag)
    {
        var p = PageList.FirstOrDefault(x => x.Tag == tag);
        if (p.Page == null) return;
        CurrentTag = tag;
        if (PageFrame.CurrentSourcePageType != p.Page) PageFrame.Navigate(p.Page);
        RenderRuntime();
    }
    // Drag and drop install on every page but Apps (LibraryPage handles its own drops; the events bubble up to here).
    void PageFrame_DragOver(object s, DragEventArgs e)
    {
        if (CurrentTag == "Library" || !e.DataView.Contains(Windows.ApplicationModel.DataTransfer.StandardDataFormats.StorageItems)) return;
        e.AcceptedOperation = Windows.ApplicationModel.DataTransfer.DataPackageOperation.Copy;
        e.DragUIOverride.Caption = "Install in WSM";
    }
    async void PageFrame_Drop(object s, DragEventArgs e)
    {
        if (CurrentTag == "Library" || !e.DataView.Contains(Windows.ApplicationModel.DataTransfer.StandardDataFormats.StorageItems)) return;
        var items = await e.DataView.GetStorageItemsAsync();
        Navigate("Library");                                          // the install shows its progress there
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
        var toggle = Wsm.IsAwake ? "Sleep" : "Wake";
        RtToggleIcon.Glyph = Wsm.IsAwake ? "\uE708" : "\uE768";          // moon to rest, play to wake
        ToolTipService.SetToolTip(RtToggle, Wsm.IsAwake ? "Sleep: keeps macOS in memory, wakes in seconds" : "Wake macOS");
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(RtToggle, toggle);
        RtToggle.IsEnabled = !Wsm.Blocked;
        RtStop.IsEnabled = !Wsm.Blocked && Wsm.Runtime != "stopped";

        var libraryApps = Wsm.Apps.Count(a => !SystemApps.Ids.Contains(a.S("id") ?? ""));
        AppCount.Value = libraryApps;
        AppCount.Visibility = libraryApps > 0 ? Visibility.Visible : Visibility.Collapsed;

        // Banner: a restart for the desktop profile, or the open Mac desktop (not on the Desktop page, which says so itself).
        if (Profiles.JobText != null)
        {
            Banner.Severity = InfoBarSeverity.Informational; Banner.Title = "Restarting macOS with more resources";
            Banner.Message = Profiles.JobText; Banner.ActionButton = null; Banner.IsOpen = true;
        }
        else if (Desk.Active && CurrentTag != "Desktop")
        {
            var hk = Desk.State.S("hotkey");
            Banner.Severity = InfoBarSeverity.Success;
            Banner.Title = $"Mac desktop is open on monitor {Desk.State.I("monitor") + 1}";
            Banner.Message = "Mac apps are shown inside the desktop, not in their own windows." + (string.IsNullOrEmpty(hk) ? "" : $" Press {hk} to leave.");
            if (Banner.ActionButton == null)
            {
                var b = new Button { Content = "Back to app windows" };
                b.Click += async (_, _) => await Desk.SendAsync("close");
                Banner.ActionButton = b;
            }
            Banner.IsOpen = true;
        }
        else { Banner.IsOpen = false; Banner.ActionButton = null; }
        BannerHost.Visibility = Banner.IsOpen ? Visibility.Visible : Visibility.Collapsed;
    }

    async void RtToggle_Click(object s, RoutedEventArgs e) { RtToggle.IsEnabled = false; await Wsm.ToggleSleepAsync(); }
    async void RtStop_Click(object s, RoutedEventArgs e) => await Wsm.ShutDownAsync();

    public void ShowToast(string message, InfoBarSeverity severity)
    {
        ToastBar.IsOpen = false;
        ToastBar.Severity = severity; ToastBar.Message = message; ToastBar.IsOpen = true;
        toastTimer.Stop();
        toastTimer.Interval = TimeSpan.FromMilliseconds(severity == InfoBarSeverity.Error ? 7000 : 4200);
        toastTimer.Start();
    }

    // ---------- search and command palette ----------
    void Search_TextChanged(AutoSuggestBox s, AutoSuggestBoxTextChangedEventArgs e)
    {
        if (e.Reason != AutoSuggestionBoxTextChangeReason.UserInput) return;
        var q = s.Text.Trim();
        s.ItemsSource = q.Length == 0 ? null : Match(q).Select(x => $"{x.Label} · {PageList.First(p => p.Tag == x.Tag).Title}").Take(12).ToList();
    }
    static IEnumerable<(string Label, string Tag)> Match(string q)
    {
        var terms = q.ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries);
        return PageList.Select(p => (p.Title, p.Tag)).Concat(SearchIndex).Where(x => terms.All(t => x.Item1.ToLowerInvariant().Contains(t)));
    }
    void Search_SuggestionChosen(AutoSuggestBox s, AutoSuggestBoxSuggestionChosenEventArgs e)
    {
        var label = ((string)e.SelectedItem).Split(" · ")[0];
        var hit = Match(label).FirstOrDefault();
        if (hit.Tag != null) Navigate(hit.Tag);
    }
    void Search_QuerySubmitted(AutoSuggestBox s, AutoSuggestBoxQuerySubmittedEventArgs e)
    {
        if (e.ChosenSuggestion != null) return;
        var hit = Match(e.QueryText.Trim()).FirstOrDefault();
        if (hit.Tag != null) { Navigate(hit.Tag); s.Text = ""; }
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
