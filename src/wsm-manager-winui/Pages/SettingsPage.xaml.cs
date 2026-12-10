using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

public sealed partial class SettingsPage : Page
{
    bool rendering;
    JsonNode? gpu, update;
    readonly DispatcherTimer updatePoll = new() { Interval = TimeSpan.FromMilliseconds(1500) };
    readonly DispatcherTimer passwordHide = new() { Interval = TimeSpan.FromSeconds(60) };
    readonly DispatcherTimer guestPoll = new() { Interval = TimeSpan.FromMilliseconds(1500) };
    bool shown;   // a refresh that ends after the page was left must not start the guest poll again

    public SettingsPage()
    {
        InitializeComponent();
        updatePoll.Tick += async (_, _) => { updatePoll.Stop(); await RefreshUpdate(); };
        passwordHide.Tick += (_, _) => HidePassword();
        guestPoll.Tick += async (_, _) => { guestPoll.Stop(); await RefreshGuest(); };
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        shown = true;
        Wsm.Changed += RenderRuntime;
        RenderRuntime();
        // The runtime password needs wsm_manager_bridge.dll (the same code the launcher ran in-process); without it the section stays hidden.
        AccountSection.Visibility = Bridge.Available ? Visibility.Visible : Visibility.Collapsed;
        await Task.WhenAll(RefreshAutoStart(), RefreshScale(), RefreshStorage(), RefreshGpu(), RefreshUpdate(), RefreshShortcuts(), RefreshShell(), RefreshGuest());
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        shown = false;
        Wsm.Changed -= RenderRuntime;
        updatePoll.Stop();
        guestPoll.Stop();
        HidePassword();
        NewPassword.Password = ConfirmPassword.Password = "";
    }

    void RenderRuntime()
    {
        RuntimeBadge.Set(Wsm.StateLabel, Badge.ToneOf(Wsm.Status.Tone));
        ToolTipService.SetToolTip(RuntimeBadge, Wsm.Status.Text);
        double used = Wsm.Vm.D("working_set_mb"), ram = Wsm.Vm.D("ram_mb");
        RuntimeMem.Text = used > 0 ? $"{Fmt.Gb(used)} of {Fmt.Gb(ram)}" : ram > 0 ? $"Up to {Fmt.Gb(ram)}" : "";
    }

    // ---------- general ----------
    async Task RefreshAutoStart()
    {
        var r = await Api.Get("/api/settings/auto-start");
        if (r.Offline) return;
        rendering = true; AutoStartSwitch.IsOn = r.Json.B("enabled"); rendering = false;
    }
    async void AutoStart_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        AutoStartSwitch.IsEnabled = false;
        var r = await Api.Post("/api/settings/auto-start", AutoStartSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        AutoStartSwitch.IsEnabled = true;
        await RefreshAutoStart();
    }

    // ---------- WSM tools in macOS ----------
    async Task RefreshGuest()
    {
        guestPoll.Stop();
        var r = await Api.Get("/api/guest/status");
        if (r.Offline) return;
        var v = MacApps.Guest(r.Json);
        GuestCard.Visibility = v == null ? Visibility.Collapsed : Visibility.Visible;
        if (v == null) return;
        GuestCard.Note(v.Note);
        GuestVersion.Text = v.Version;
        GuestVersion.Visibility = v.Version.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        GuestCheck.IsEnabled = v.CheckEnabled;
        GuestCheck.Content = v.CheckText;
        GuestUpdate.Content = v.UpdateText;
        GuestUpdate.Visibility = v.ShowUpdate ? Visibility.Visible : Visibility.Collapsed;
        GuestReinstall.Visibility = v.ShowReinstall ? Visibility.Visible : Visibility.Collapsed;
        if (v.Poll && shown) guestPoll.Start();
    }
    async Task GuestJob(string path, JsonNode? body = null)
    {
        GuestCheck.IsEnabled = false;
        var r = body == null ? await Api.Post(path) : await Api.Post(path, body);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : MacApps.GuestJobError(r), InfoBarSeverity.Error);
        await RefreshGuest();
    }
    async void GuestCheck_Click(object s, RoutedEventArgs e) => await GuestJob("/api/guest/check");
    async void GuestUpdate_Click(object s, RoutedEventArgs e) => await GuestJob("/api/guest/update", new JsonObject());
    async void GuestReinstall_Click(object s, RoutedEventArgs e)
    {
        if (!await Ui.Confirm("Reinstall WSM's tools in macOS?", "Mac apps keep running. The tools are rebuilt in macOS, which can take a few minutes.", "Reinstall")) return;
        await GuestJob("/api/guest/update", new JsonObject { ["force"] = true });
    }

    async Task RefreshScale()
    {
        var r = await Api.Get("/api/settings/ui-scale");
        if (r.Offline || r.Json.S("setting") is not { } setting) return;
        rendering = true;
        var item = ScaleBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == setting);
        if (item == null) { item = new ComboBoxItem { Content = setting + "%", Tag = setting }; ScaleBox.Items.Add(item); }
        ScaleBox.SelectedItem = item;
        rendering = false;
        ScaleCard.Note(setting == "auto" ? $"Follows Windows: {r.Json.I("scale")}%." : null);
    }
    async void Scale_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || ScaleBox.SelectedItem is not ComboBoxItem { Tag: string v }) return;
        ScaleBox.IsEnabled = false;
        var r = await Api.Post("/api/settings/ui-scale", v);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the size.", InfoBarSeverity.Error);
        ScaleBox.IsEnabled = true;
        await RefreshScale();
    }

    async Task RefreshStorage()
    {
        var r = await Api.Get("/api/system/storage");
        if (r.Offline || r.Json is null) return;
        var s = r.Json;
        StorageCard.Visibility = Visibility.Visible;
        // Only a real drive letter is shown: some wsmd builds report "\\" when the disk's path starts with \\?\.
        var drive = s.S("drive") ?? "";
        bool known = System.Text.RegularExpressions.Regex.IsMatch(drive, "^[A-Za-z]:$");
        var bus = s.S("bus") switch { "nvme" => "NVMe SSD", "usb" => "USB drive", "sata" => "SATA", _ => "" };
        DriveBadge.Text = known ? (bus.Length > 0 ? $"{drive.ToUpperInvariant()} · {bus}" : drive.ToUpperInvariant()) : bus;
        DriveBadge.Visibility = DriveBadge.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        bool slow = known && s.B("slow");
        DriveBadge.Tone = slow ? "busy" : "neutral";
        StorageCard.Note(slow ? "On a hard disk: Mac apps start much faster from an SSD." : null);
        // Freeing space rewrites the disk, which would discard restore points: say so while there are any.
        var points = (await Api.Get("/api/snapshots")).Json.A("points").Items().Count();
        ToolTipService.SetToolTip(FreeSpaceButton, points > 0
            ? "Not available while restore points exist: it rewrites the disk and would discard them."
            : "Gives unused space inside macOS back to Windows. Runs the next time no Mac app is open.");
    }
    async void FreeSpace_Click(object s, RoutedEventArgs e) => await Diagnostics.FreeUpSpace();

    // ---------- graphics ----------
    async Task RefreshGpu()
    {
        var r = (await Api.Get("/api/settings/gpu")).Json;
        var adapters = r.A("adapters").Items().ToList();
        if (adapters.Count < 2) { GpuCard.Visibility = Visibility.Collapsed; return; }   // one card: nothing to choose
        gpu = r;
        rendering = true;
        try
        {
            GpuBox.Items.Clear();
            GpuBox.Items.Add(new ComboBoxItem { Content = "Auto", Tag = "" });
            foreach (var a in adapters) GpuBox.Items.Add(new ComboBoxItem { Content = a.S("name") + (a.B("experimental") ? " (experimental)" : ""), Tag = a.S("id") ?? "" });
            var selected = r.S("selected") ?? "";
            GpuBox.SelectedItem = GpuBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == selected && selected.Length > 0) ?? GpuBox.Items[0];
            var cur = adapters.FirstOrDefault(a => a.S("id") == selected);
            GpuCard.Note(cur.B("experimental") ? "macOS may stay black on this card. Choose Auto to go back." : "Cards other than Auto, especially AMD, may render incorrectly.");
            GpuCard.Visibility = Visibility.Visible;
        }
        finally { rendering = false; }
    }
    async void Gpu_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || GpuBox.SelectedItem is not ComboBoxItem { Tag: string want }) return;
        var a = gpu.A("adapters").Items().FirstOrDefault(x => x.S("id") == want);
        if (a.B("experimental") && !await Ui.Confirm($"Use {a.S("name")}?", "This card is experimental: macOS may stay black on it. You can switch back to Auto here.", "Use it"))
        { await RefreshGpu(); return; }
        var r = await Api.Post("/api/settings/gpu", want.Length > 0 ? want : "auto");
        await RefreshGpu();
        if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't change the graphics card.", InfoBarSeverity.Error); return; }
        if (r.Json.B("restart_needed"))
        {
            if (await Ui.Confirm("Restart macOS now?", "The new graphics card is used after a restart. Open Mac apps will close.", "Restart")) await Wsm.RestartAsync("macOS is restarting.");
            else Ui.Toast("Saved. It applies the next time macOS starts.");
        }
        else Ui.Toast("Saved.", InfoBarSeverity.Success);
    }

    // ---------- updates ----------
    async Task RefreshUpdate()
    {
        var r = await Api.Get("/api/update/status");
        if (r.Offline || r.Json is not JsonObject u) return;
        update = u;
        var current = u.S("current") ?? "";
        UpdateCard.Header = current.Length > 0 ? $"WSM {current}" : "WSM";
        rendering = true; AutoUpdateSwitch.IsOn = u.B("automatic"); rendering = false;
        bool checking = u.B("checking"), installing = u.B("installing");
        UpdateButton.IsEnabled = !(checking || installing);
        var latest = u.S("latest");
        string? note = null;
        if (installing) { note = "WSM closes and opens again."; UpdateButton.Content = $"Installing {latest}"; }
        else if (checking) UpdateButton.Content = "Checking";
        else if (u.B("available")) UpdateButton.Content = $"Update to {latest}";
        else { note = u.S("error") is { Length: > 0 } err ? err : null; UpdateButton.Content = "Check for updates"; }
        UpdateCard.Note(note);
        ToolTipService.SetToolTip(UpdateButton, u.D("checked_at") > 0
            ? $"Last checked {DateTimeOffset.FromUnixTimeSeconds((long)u.D("checked_at")).LocalDateTime:g}" + (u.B("winget") ? ". Installs through winget." : "")
            : null);
        if (checking) updatePoll.Start();
    }
    async void Update_Click(object s, RoutedEventArgs e) { await Updates.Run(update); await RefreshUpdate(); }
    async void AutoUpdate_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        var r = await Api.Post("/api/update/auto", AutoUpdateSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the update setting.", InfoBarSeverity.Error);
        await RefreshUpdate();
    }

    // ---------- runtime password (through wsm_manager_bridge.dll, never over HTTP) ----------
    void Message(string text) { PasswordMessage.Text = text; PasswordMessage.Visibility = text.Length > 0 ? Visibility.Visible : Visibility.Collapsed; }
    async void PasswordShow_Click(object s, RoutedEventArgs e)
    {
        if (PasswordCopy.Visibility == Visibility.Visible) { HidePassword(); return; }
        PasswordShow.IsEnabled = false;
        Message("Reading the password.");
        var r = await Bridge.GetRuntimePassword();
        PasswordShow.IsEnabled = true;
        if (!r.Ok) { Message(r.Value.Length > 0 ? r.Value : "Password is unavailable."); return; }
        Message("");
        PasswordText.Text = r.Value;
        PasswordCopy.Visibility = Visibility.Visible;
        PasswordShow.Content = "Hide";
        passwordHide.Stop(); passwordHide.Start();          // never left on screen
    }
    void HidePassword()
    {
        passwordHide.Stop();
        PasswordText.Text = "Hidden";
        PasswordCopy.Visibility = Visibility.Collapsed;
        PasswordShow.Content = "Show";
    }
    void PasswordCopy_Click(object s, RoutedEventArgs e) => Ui.Copy(PasswordText.Text, "Password copied.");
    void ConfirmPassword_KeyDown(object s, Microsoft.UI.Xaml.Input.KeyRoutedEventArgs e)
    {
        if (e.Key == Windows.System.VirtualKey.Enter) { e.Handled = true; SavePassword_Click(s, e); }
    }
    async void SavePassword_Click(object s, RoutedEventArgs e)
    {
        var value = NewPassword.Password;
        if (value != ConfirmPassword.Password) { Message("Passwords do not match."); return; }
        if (value.Length is < 8 or > 128 || value.Any(c => c < 0x20 || c > 0x7e)) { Message("Use 8–128 standard printable characters."); return; }
        SavePassword.IsEnabled = false;
        Message("Changing password. macOS starts if it was resting.");
        var r = await Bridge.ChangeRuntimePassword(value);
        SavePassword.IsEnabled = true;
        Message(r.Ok ? "Password updated." : r.Value.Length > 0 ? r.Value : "Password could not be changed.");
        if (r.Ok)
        {
            NewPassword.Password = ConfirmPassword.Password = "";
            PasswordCard.IsExpanded = false;
            HidePassword();
        }
    }

    // ---------- diagnostics ----------
    async void SaveLogs_Click(object s, RoutedEventArgs e) => await Diagnostics.SaveLogs();
    async void CopyReport_Click(object s, RoutedEventArgs e) => await Diagnostics.CopyBugReport();
    async void Repair_Click(object s, RoutedEventArgs e)
    {
        if (await Ui.Confirm("Repair the runtime?", "Setup opens and reinstalls the runtime. Shared files are kept.", "Open setup")) App.Main!.ShowSetup();
    }

    // ---- Windows integration: GET/POST /api/settings/native-resample and /iconic-thumbnails, body "on" or "off". Hidden on an older wsmd.
    async Task RefreshShell()
    {
        var n = await Api.Get("/api/settings/native-resample");
        var t = await Api.Get("/api/settings/iconic-thumbnails");
        rendering = true;
        if (n.Json.Bn("enabled") is bool nOn) { NativeCard.Visibility = Visibility.Visible; NativeSwitch.IsOn = nOn; }
        else NativeCard.Visibility = Visibility.Collapsed;
        if (t.Json.Bn("enabled") is bool tOn) { TaskbarSection.Visibility = Visibility.Visible; IconicSwitch.IsOn = tOn; }
        else TaskbarSection.Visibility = Visibility.Collapsed;
        rendering = false;
    }
    async Task Flip(ToggleSwitch sw, string path)
    {
        if (rendering) return;
        sw.IsEnabled = false;
        var r = await Api.Post(path, sw.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        sw.IsEnabled = true;
        await RefreshShell();
    }
    async void Native_Toggled(object s, RoutedEventArgs e) => await Flip(NativeSwitch, "/api/settings/native-resample");
    async void Iconic_Toggled(object s, RoutedEventArgs e) => await Flip(IconicSwitch, "/api/settings/iconic-thumbnails");

    // ---- Global shortcuts: GET /api/settings/hotkeys {hotkeys:[{action,label,chord,default,status}], conflicts:[{a,b,chord}]};
    // POST {action, chord} with "" for off and "default" to reset; 409 {error} when it can't be used.
    async Task RefreshShortcuts()
    {
        var r = await Api.Get("/api/settings/hotkeys");
        if (r.Status is < 200 or >= 300 || r.Json.A("hotkeys") is null) { ShortcutsSection.Visibility = Visibility.Collapsed; return; }
        ShortcutsSection.Visibility = Visibility.Visible;
        RenderShortcuts(r.Json);
    }
    void RenderShortcuts(JsonNode? j)
    {
        ShortcutList.Children.Clear();
        var conflicts = j.A("conflicts").Items().ToList();
        foreach (var h in j.A("hotkeys").Items())
        {
            string action = h.S("action") ?? "", label = h.S("label") ?? action, chord = h.S("chord") ?? "", def = h.S("default") ?? "", status = h.S("status") ?? "ok";
            var clash = conflicts.FirstOrDefault(c => c.S("a") == action || c.S("b") == action);
            var card = new SettingsCard { Header = label, HeaderIcon = new FontIcon { Glyph = action switch { "show-hide" => "\uE8A7", "launcher" => "\uE721", "pause-resume" => "\uE769", _ => "\uE7F4" } } };
            card.Note(clash != null ? $"Same shortcut as another action ({clash.S("chord")})." : chord.Length > 0 && status != "ok" ? $"Not active: {status}" : null);
            var edit = new Button { Content = new FontIcon { Glyph = "\uE70F", FontSize = 14 } };
            ToolTipService.SetToolTip(edit, "Change"); Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(edit, $"Change {label}");
            edit.Click += async (_, _) => await ShortcutDialog.Show(label, chord, c => SaveShortcut(action, c));
            var more = new Button { Content = new FontIcon { Glyph = "\uE712", FontSize = 14 } };
            ToolTipService.SetToolTip(more, "More"); Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(more, $"More options for {label}");
            var menu = new MenuFlyout();
            var off = new MenuFlyoutItem { Text = "Turn off", IsEnabled = chord.Length > 0 };
            off.Click += async (_, _) => { if (await SaveShortcut(action, "") is { } why) Ui.Toast(why, InfoBarSeverity.Error); };
            var reset = new MenuFlyoutItem { Text = $"Reset to {def}", IsEnabled = chord != def };
            reset.Click += async (_, _) => { if (await SaveShortcut(action, "default") is { } why) Ui.Toast(why, InfoBarSeverity.Error); };
            menu.Items.Add(off); menu.Items.Add(reset);
            more.Flyout = menu;
            card.Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Children = { new KeyCaps { Chord = chord, Accent = clash == null && status == "ok" }, edit, more } };
            ShortcutList.Children.Add(card);
        }
    }
    async Task<string?> SaveShortcut(string action, string chord)
    {
        var r = await Api.Post("/api/settings/hotkeys", new JsonObject { ["action"] = action, ["chord"] = chord });
        if (r.Offline) return Wsm.NoService;
        if (!r.Ok || r.Json.A("hotkeys") is null) return r.Error ?? "That shortcut can't be used.";
        RenderShortcuts(r.Json);
        return null;
    }
}
