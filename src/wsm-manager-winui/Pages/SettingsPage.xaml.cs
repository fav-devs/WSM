using System.Text.Json.Nodes;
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

    public SettingsPage()
    {
        InitializeComponent();
        updatePoll.Tick += async (_, _) => { updatePoll.Stop(); await RefreshUpdate(); };
        passwordHide.Tick += (_, _) => HidePassword();
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        Wsm.Changed += RenderRuntime;
        RenderRuntime();
        // The runtime password needs wsm_manager_bridge.dll (the same code the launcher ran in-process); without it the section stays hidden.
        AccountSection.Visibility = Bridge.Available ? Visibility.Visible : Visibility.Collapsed;
        await Task.WhenAll(RefreshAutoStart(), RefreshScale(), RefreshStorage(), RefreshGpu(), RefreshUpdate());
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        Wsm.Changed -= RenderRuntime;
        updatePoll.Stop();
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
}
