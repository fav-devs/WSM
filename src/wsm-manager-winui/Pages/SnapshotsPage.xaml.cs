using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// Restore points, clones and which Mac is active, like the web Manager's Snapshots view.
// GET /api/snapshots, /api/snapshots/space, /api/vms; POST /api/snapshots { action: create|restore|delete|export|import|settings },
// /api/vm/clone, /api/vm/activate. One background job at a time, polled every second while it runs.
public sealed partial class SnapshotsPage : Page
{
    static readonly Dictionary<string, string> Reason = new()
    { ["update"] = "Before update", ["repair"] = "Before repair", ["restore"] = "Before restore", ["risky"] = "Before a risky change" };
    static readonly Dictionary<string, string> JobTitle = new()
    {
        ["create"] = "Creating a restore point", ["restore"] = "Restoring", ["delete"] = "Deleting a restore point", ["clone"] = "Cloning the Mac",
        ["activate"] = "Switching Macs", ["export"] = "Exporting a backup", ["import"] = "Importing a backup",
    };
    bool rendering, visible;
    JsonNode? snap, space;
    List<JsonNode> vms = new();
    string jobSeen = "";
    readonly DispatcherTimer poll = new() { Interval = TimeSpan.FromSeconds(1) };

    public SnapshotsPage()
    {
        InitializeComponent();
        poll.Tick += async (_, _) => { poll.Stop(); await Refresh(); };
        BackupDir.Text = Store.Get("backup-dir")?.GetValue<string>() ?? "";
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e) { visible = true; await Refresh(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) { visible = false; poll.Stop(); }

    static string When(JsonNode? n, string k) => DateTimeOffset.FromUnixTimeSeconds((long)n.D(k)).LocalDateTime.ToString("g");

    async Task Refresh()
    {
        var all = await Task.WhenAll(Api.Get("/api/snapshots"), Api.Get("/api/snapshots/space"), Api.Get("/api/vms"));
        var (s, sp, v) = (all[0], all[1], all[2]);
        if (s.Json.Bn("ok") != true || s.Json.A("points") == null || sp.Json.Bn("ok") != true)
        {
            snap = null;
            Group.Visibility = Visibility.Collapsed;
            Unavailable.Message = s.Offline ? Wsm.NoService : "This version of WSM's background service doesn't support restore points yet, or macOS isn't installed. Update WSM, then check here again.";
            Unavailable.IsOpen = true;
            CreateHeader.IsEnabled = false;
            return;
        }
        snap = s.Json; space = sp.Json; vms = v.Json.A("vms").Items().ToList();
        Render();
        if (snap.N("job").S("state") == "running" && visible) poll.Start();
    }

    void Render()
    {
        var s = snap!; var sp = space!;
        bool installed = s.B("installed");
        Group.Visibility = installed ? Visibility.Visible : Visibility.Collapsed;
        Unavailable.IsOpen = !installed;
        var job = s.N("job"); var state = job.S("state"); bool running = state == "running";

        // job
        if (running)
        {
            var pct = job.D("percent", -1);
            JobBar.Severity = InfoBarSeverity.Informational;
            JobBar.Title = JobTitle.GetValueOrDefault(job.S("op") ?? "", "Working");
            JobBar.Message = (job.S("message") ?? "") + (pct is >= 0 and < 100 ? $" {Math.Round(pct)}%" : "") + ". Keep WSM open.";
            JobProgress.IsIndeterminate = pct < 0; JobProgress.Value = Math.Max(0, pct); JobProgress.Visibility = Visibility.Visible;
            JobBar.IsOpen = true;
        }
        else if (state == "error")
        {
            JobBar.Severity = InfoBarSeverity.Error; JobBar.Title = "That didn't work"; JobBar.Message = job.S("error") ?? "Unknown error.";
            JobProgress.Visibility = Visibility.Collapsed; JobBar.IsOpen = true;
        }
        else JobBar.IsOpen = false;
        if (state == "done")
        {
            var key = job.D("finished") > 0 ? job.D("finished").ToString() : job.S("op") + job.S("message");
            if (jobSeen.Length > 0 && key != jobSeen && job.S("op") is { Length: > 0 }) Ui.Toast("Done.", InfoBarSeverity.Success);
            jobSeen = key;
        }
        else if (jobSeen.Length == 0) jobSeen = "-";

        // space
        double used = sp.D("disk_file_bytes"), free = sp.D("free_bytes");
        var points = s.A("points").Items().ToList();
        DiskText.Text = Fmt.Bytes(used);
        bool low = free < sp.D("reserve_bytes") * 2;
        FreeBadge.Set($"{Fmt.Bytes(free)} free", low ? "busy" : "neutral", low ? "\uE7BA" : "\uEDA2");
        BarDisk.Width = new GridLength(used, GridUnitType.Star); BarFree.Width = new GridLength(Math.Max(0, free), GridUnitType.Star);
        ToolTipService.SetToolTip(SpaceBar, $"Mac disk {Fmt.Bytes(used)}, free on this drive {Fmt.Bytes(free)}");
        SpaceDetail.Text = points.Count > 0 ? $"Restore points hold about {Fmt.Bytes(sp.D("points_estimate_bytes"))}. Deleting one frees room inside the disk, not on Windows." : "";
        SpaceDetail.Visibility = points.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        var blocked = new List<string>();
        if (!sp.B("can_create") && sp.S("create_blocked_reason") is { Length: > 0 } why) blocked.Add(why);
        if (s.B("journal_pending")) blocked.Add("WSM is finishing an interrupted operation. The Mac starts again when it is done.");
        BlockedBar.Message = string.Join(" ", blocked); BlockedBar.IsOpen = blocked.Count > 0;

        // controls
        bool busy = running || s.B("journal_pending");
        CreateHeader.IsEnabled = CreateButton.IsEnabled = !busy && sp.B("can_create");
        CloneButton.IsEnabled = !busy && sp.B("can_clone");
        ImportButton.IsEnabled = !busy;
        ToolTipService.SetToolTip(CloneButton, sp.B("can_clone") ? $"Needs about {Fmt.Bytes(sp.D("clone_need_bytes") + sp.D("reserve_bytes"))} free" : sp.S("clone_blocked_reason"));
        CloneCard.Note($"Needs about {Fmt.Bytes(sp.D("clone_need_bytes") + sp.D("reserve_bytes"))} free.");

        rendering = true;
        try
        {
            var st = s.N("settings");
            Select(KeepBox, st.I("max_auto").ToString(), st.I("max_auto").ToString());
            Select(ReserveBox, st.I("reserve_gb").ToString(), $"{st.I("reserve_gb")} GB");
            UpdSwitch.IsOn = st.B("auto_update"); RepSwitch.IsOn = st.B("auto_repair");
        }
        finally { rendering = false; }

        // restore points: a card per point on a horizontal rail, oldest first, then a "Now" stop
        PointList.Children.Clear();
        var ordered = points.OrderBy(p => p.D("created")).ToList();
        RailLine.Visibility = ordered.Count == 0 ? Visibility.Collapsed : Visibility.Visible;
        if (ordered.Count == 0)
        {
            var empty = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, VerticalAlignment = VerticalAlignment.Center };
            empty.Children.Add(new FontIcon { Glyph = "", FontSize = 24, Foreground = Vis.Res("TextFillColorSecondaryBrush") });
            empty.Children.Add(new TextBlock { Text = "No restore points yet", VerticalAlignment = VerticalAlignment.Center });
            PointList.Children.Add(new Border { Style = (Style)Application.Current.Resources["Tile"], Padding = new Thickness(16, 14, 16, 14), MinWidth = 320, Child = empty });
        }
        foreach (var p in ordered)
        {
            bool auto = p.S("kind") == "auto", inImage = p.B("in_image");
            var name = p.S("name") ?? "";
            var body = new StackPanel { Spacing = 6 };
            body.Children.Add(new TextBlock { Text = name, Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"], TextTrimming = TextTrimming.CharacterEllipsis });
            body.Children.Add(new TextBlock { Text = When(p, "created"), Style = (Style)Application.Current.Resources["TileLabel"] });
            var badges = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
            var kind = new Badge(); kind.Set(auto ? Reason.GetValueOrDefault(p.S("reason") ?? "", "Automatic") : "Yours", auto ? "neutral" : "accent", auto ? "\uE823" : "\uE77B");
            badges.Children.Add(kind);
            if (!inImage) { var miss = new Badge(); miss.Set("Missing", "bad"); badges.Children.Add(miss); }
            else if (p.D("grown_bytes") > 0)
            {
                var size = new Badge(); size.Set("+" + Fmt.Bytes(p.D("grown_bytes")), "neutral", "\uEDA2");
                ToolTipService.SetToolTip(size, "Space the Mac's changes since then take");
                badges.Children.Add(size);
            }
            body.Children.Add(badges);

            var restore = new Button { Content = "Restore", IsEnabled = !busy && inImage };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(restore, $"Restore {name}");
            restore.Click += async (_, _) => await RestorePoint(p);
            var menu = new MenuFlyout();
            void Item(string text, string glyph, bool enabled, Func<Task> run)
            {
                var i = new MenuFlyoutItem { Text = text, Icon = new FontIcon { Glyph = glyph }, IsEnabled = enabled };
                i.Click += async (_, _) => await run();
                menu.Items.Add(i);
            }
            Item("Clone", "\uE8C8", !busy && inImage, () => CloneFrom(p));
            Item("Export", "\uEDE1", !busy && inImage, () => Export(p));
            menu.Items.Add(new MenuFlyoutSeparator());
            Item("Delete", "\uE74D", !busy, () => Delete(p));
            var more = new Button { Content = new FontIcon { Glyph = "\uE712", FontSize = 14 }, Flyout = menu };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(more, $"More options for {name}");
            ToolTipService.SetToolTip(more, "More options");
            body.Children.Add(new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Margin = new Thickness(0, 6, 0, 0), Children = { restore, more } });

            var card = Stop(auto ? "\uE823" : "\uE722", !auto, body);
            if (p.S("notes") is { Length: > 0 } notes) ToolTipService.SetToolTip(card, notes);
            PointList.Children.Add(card);
        }
        if (ordered.Count > 0)
        {
        var now = new StackPanel { Width = 40, Spacing = 4, VerticalAlignment = VerticalAlignment.Top };
        now.Children.Add(Dot("\uE7F8", true, true));
        now.Children.Add(new TextBlock { Text = "Now", HorizontalAlignment = HorizontalAlignment.Center, Style = (Style)Application.Current.Resources["TileLabel"] });
        PointList.Children.Add(now);
        }
        TimelineScroll.UpdateLayout();
        TimelineScroll.ChangeView(TimelineScroll.ScrollableWidth, null, null, true);       // newest in view

        // Macs, when there is more than one
        VmList.Children.Clear();
        if (vms.Count > 1)
            foreach (var m in vms)
            {
                var label = m.S("label") ?? "";
                var header = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
                header.Children.Add(new TextBlock { Text = label });
                if (m.B("active")) header.Children.Add(new Border { Style = (Style)Application.Current.Resources["Tag"], Child = new TextBlock { Text = "Active Mac", FontSize = 12 } });
                object? content = null;
                if (!m.B("active"))
                {
                    var b = new Button { Content = "Make active", IsEnabled = !busy };
                    Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(b, $"Make {label} the active Mac");
                    b.Click += async (_, _) => await Activate(m);
                    content = b;
                }
                VmList.Children.Add(new SettingsCard
                {
                    Header = header, HeaderIcon = new FontIcon { Glyph = "\uE7F8" }, Content = content,
                    Description = $"{Fmt.Bytes(m.D("disk_bytes"))} · network port {m.I("ssh_port")}" + (m.S("source") is { Length: > 0 } src ? $" · cloned from {src}" : ""),
                });
            }
    }
    static void Select(ComboBox box, string tag, string label)
    {
        var item = box.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == tag);
        if (item == null) { item = new ComboBoxItem { Content = label, Tag = tag }; box.Items.Add(item); }
        box.SelectedItem = item;
    }

    // Every action needs the Mac off: when it runs, ask once and let WSM shut it down cleanly first.
    async Task<JsonObject?> Ask(string title, string text, string ok, JsonObject body)
    {
        bool running = snap.B("vm_running");
        if (running) text += " macOS is running: WSM shuts it down cleanly first and open Mac apps close. It starts again when you open an app.";
        if (!await Ui.Confirm(title, text, ok)) return null;
        body["shutdown_first"] = running;
        return body;
    }
    async Task<bool> Send(string path, JsonObject? body)
    {
        if (body == null) return false;
        var r = await Api.Post(path, body, Api.Slow);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "That didn't work.", InfoBarSeverity.Error);
        await Refresh();
        return r.Ok;
    }

    async void Create_Click(object s, RoutedEventArgs e)
    {
        var name = SnapName.Text.Trim();
        if (name.Length == 0) name = "Restore point " + DateTime.Now.ToShortDateString();
        var b = await Ask("Create a restore point?", "The Mac is saved exactly as it is now.", "Create",
            new JsonObject { ["action"] = "create", ["name"] = name, ["notes"] = SnapNotes.Text.Trim() });
        if (await Send("/api/snapshots", b)) SnapName.Text = SnapNotes.Text = "";
    }
    async Task RestorePoint(JsonNode p)
    {
        var safe = snap.N("settings").B("safety_before_restore") ? " WSM first saves today's state as \"Before restore\" so you can undo this." : " This can't be undone.";
        await Send("/api/snapshots", await Ask("Restore this restore point?",
            $"Changes since {When(p, "created")} will be lost: files, apps and settings in macOS go back to \"{p.S("name")}\"." + safe, "Restore",
            new JsonObject { ["action"] = "restore", ["seq"] = p.I("seq") }));
    }
    async Task Delete(JsonNode p) => await Send("/api/snapshots", await Ask("Delete this restore point?",
        $"\"{p.S("name")}\" is removed. The Mac itself is not changed. The space is reused inside the disk, not returned to Windows.", "Delete",
        new JsonObject { ["action"] = "delete", ["seq"] = p.I("seq") }));
    async Task CloneFrom(JsonNode p)
    {
        var label = CloneName.Text.Trim() is { Length: > 0 } n ? n : $"{p.S("name")} clone";
        await Send("/api/vm/clone", await Ask($"Clone \"{p.S("name")}\"?",
            $"A new Mac \"{label}\" is made from this restore point. It needs about {Fmt.Bytes(space.D("clone_need_bytes"))} of free space and takes a while.", "Clone",
            new JsonObject { ["label"] = label, ["from_seq"] = p.I("seq"), ["compress"] = true }));
    }
    async void Clone_Click(object s, RoutedEventArgs e)
    {
        var label = CloneName.Text.Trim() is { Length: > 0 } n ? n : "Clone";
        if (await Send("/api/vm/clone", await Ask("Clone this Mac?",
            $"A copy of the Mac as it is now is made as \"{label}\". It needs about {Fmt.Bytes(space.D("clone_need_bytes"))} of free space and takes a while.", "Clone",
            new JsonObject { ["label"] = label, ["from_seq"] = 0, ["compress"] = true }))) CloneName.Text = "";
    }
    async Task Export(JsonNode p)
    {
        var dir = BackupDir.Text.Trim();
        if (dir.Length == 0) { Ui.Toast("Choose a backup folder first (a USB drive or network folder).", InfoBarSeverity.Warning); BackupDir.Focus(FocusState.Programmatic); return; }
        Store.Set("backup-dir", dir);
        var need = space.D("clone_need_bytes") > 0 ? $" It needs up to {Fmt.Bytes(space.D("clone_need_bytes"))} free there." : "";
        await Send("/api/snapshots", await Ask($"Export \"{p.S("name")}\"?",
            $"A backup of this restore point is written to {dir}.{need} Keep that drive connected until it finishes. If it stops, run it again and finished files are reused.", "Export",
            new JsonObject { ["action"] = "export", ["seq"] = p.I("seq"), ["dest"] = dir, ["compress"] = true }));
    }
    async void Import_Click(object s, RoutedEventArgs e)
    {
        var dir = ImportDir.Text.Trim();
        if (dir.Length == 0) { Ui.Toast("Choose the backup folder to import.", InfoBarSeverity.Warning); ImportDir.Focus(FocusState.Programmatic); return; }
        if (await Send("/api/snapshots", await Ask("Import this backup?",
            $"A new Mac is made from {dir}. WSM checks every file against its checksum and needs about as much free space as the backup holds. Your current Mac is not changed.", "Import",
            new JsonObject { ["action"] = "import", ["dir"] = dir, ["label"] = "" }))) ImportDir.Text = "";
    }
    async Task Activate(JsonNode m) => await Send("/api/vm/activate", await Ask($"Use \"{m.S("label")}\" as your Mac?",
        "WSM switches to this Mac. Your apps, files and the other Mac stay as they are and you can switch back here.", "Switch",
        new JsonObject { ["dir"] = m.S("dir") }));

    async Task Setting(JsonObject patch)
    {
        patch["action"] = "settings";
        var r = await Api.Post("/api/snapshots", patch);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't save the setting.", InfoBarSeverity.Error);
        await Refresh();
    }
    async void Keep_Changed(object s, SelectionChangedEventArgs e)
    { if (!rendering && KeepBox.SelectedItem is ComboBoxItem { Tag: string v }) await Setting(new JsonObject { ["max_auto"] = int.Parse(v) }); }
    async void Reserve_Changed(object s, SelectionChangedEventArgs e)
    { if (!rendering && ReserveBox.SelectedItem is ComboBoxItem { Tag: string v }) await Setting(new JsonObject { ["reserve_gb"] = int.Parse(v) }); }
    async void Upd_Toggled(object s, RoutedEventArgs e) { if (!rendering) await Setting(new JsonObject { ["auto_update"] = UpdSwitch.IsOn }); }
    async void Rep_Toggled(object s, RoutedEventArgs e) { if (!rendering) await Setting(new JsonObject { ["auto_repair"] = RepSwitch.IsOn }); }

    // Folder pickers: unpackaged apps must hand the picker the window it belongs to.
    static async Task<string?> PickFolder()
    {
        var picker = new Windows.Storage.Pickers.FolderPicker();
        picker.FileTypeFilter.Add("*");
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(App.Main!));
        try { return (await picker.PickSingleFolderAsync())?.Path; } catch { return null; }
    }
    void BackupDir_LostFocus(object s, RoutedEventArgs e) { if (BackupDir.Text.Trim().Length > 0) Store.Set("backup-dir", BackupDir.Text.Trim()); }
    async void BrowseBackup_Click(object s, RoutedEventArgs e)
    {
        if (await PickFolder() is { } path) { BackupDir.Text = path; Store.Set("backup-dir", path); }
    }
    async void BrowseImport_Click(object s, RoutedEventArgs e) { if (await PickFolder() is { } path) ImportDir.Text = path; }

    // One stop on the timeline: a dot on the rail, the card under it.
    static FrameworkElement Stop(string glyph, bool yours, UIElement body)
    {
        var col = new StackPanel { Width = 216, Spacing = 10 };
        col.Children.Add(Dot(glyph, yours, false));
        var card = new Border { Style = (Style)Application.Current.Resources["Tile"], Padding = new Thickness(16, 14, 16, 14) };
        var g = new Grid { ColumnSpacing = 12 };
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        g.ColumnDefinitions.Add(new ColumnDefinition());
        g.Children.Add(new FontIcon { Glyph = "\uE722", FontSize = 24, VerticalAlignment = VerticalAlignment.Top, Foreground = Vis.Res(yours ? "AccentTextFillColorPrimaryBrush" : "TextFillColorSecondaryBrush") });
        Grid.SetColumn((FrameworkElement)body, 1);
        g.Children.Add(body);
        card.Child = g;
        col.Children.Add(card);
        return col;
    }
    static Border Dot(string glyph, bool lit, bool filled) => new()
    {
        Width = 32, Height = 32, CornerRadius = new CornerRadius(16), HorizontalAlignment = HorizontalAlignment.Center,
        BorderThickness = new Thickness(2), BorderBrush = Vis.Res(lit ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush"),
        Background = Vis.Res(filled ? "AccentFillColorDefaultBrush" : "SolidBackgroundFillColorBaseBrush"),
        Child = new FontIcon
        {
            Glyph = glyph, FontSize = 14,
            Foreground = Vis.Res(filled ? "TextOnAccentFillColorPrimaryBrush" : lit ? "AccentTextFillColorPrimaryBrush" : "TextFillColorSecondaryBrush"),
        },
    };
}
