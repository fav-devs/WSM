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
        RuntimeCard.Description = Wsm.Status.Text;
        double used = Wsm.Vm.D("working_set_mb"), ram = Wsm.Vm.D("ram_mb");
        RuntimeMem.Text = used > 0 ? $"{Fmt.Gb(used)} in use of {Fmt.Gb(ram)}" : ram > 0 ? $"Up to {Fmt.Gb(ram)} while Mac apps are open" : "";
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
        ScaleCard.Description = setting == "auto" ? $"Auto uses Windows scaling ({r.Json.I("scale")}%)." : "How big Mac apps appear.";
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
        var s = (await Api.Get("/api/system/storage")).Json;
        if (s.S("drive") is not { Length: > 0 } drive) return;
        StorageCard.Visibility = Visibility.Visible;
        var bus = s.S("bus");
        StorageCard.Description = s.B("slow") ? $"The runtime is on a hard disk ({drive}). Mac apps start much faster from an SSD."
            : $"The runtime is on {drive}{(bus == "nvme" ? " (NVMe SSD)" : bus == "usb" ? " (USB drive)" : "")}.";
    }
    async void FreeSpace_Click(object s, RoutedEventArgs e) => await Diagnostics.FreeUpSpace();

    // ---------- graphics ----------
    async Task RefreshGpu()
    {
        var r = (await Api.Get("/api/settings/gpu")).Json;
        var adapters = r.A("adapters").Items().ToList();
        if (adapters.Count < 2) { GpuSection.Visibility = Visibility.Collapsed; return; }   // one card: nothing to choose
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
            GpuCard.Description = cur.B("experimental") ? "This card may render incorrectly: macOS can stay black. Choose Auto to go back."
                : "Auto uses the best card. Other cards, especially AMD, may render incorrectly.";
            GpuSection.Visibility = Visibility.Visible;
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
        AboutText.Text = current.Length > 0 ? $"WSM {current}" : "WSM";
        rendering = true; AutoUpdateSwitch.IsOn = u.B("automatic"); rendering = false;
        bool checking = u.B("checking"), installing = u.B("installing");
        UpdateButton.IsEnabled = !(checking || installing);
        var latest = u.S("latest");
        if (installing) { UpdateCard.Description = $"Installing WSM {latest}. WSM closes and opens again."; UpdateButton.Content = "Updating"; }
        else if (checking) { UpdateCard.Description = "Checking for updates."; UpdateButton.Content = "Checking"; }
        else if (u.B("available")) { UpdateCard.Description = $"WSM {latest} is available." + (u.B("winget") ? " It installs through winget." : ""); UpdateButton.Content = $"Update to {latest}"; }
        else if (u.S("error") is { Length: > 0 } err) { UpdateCard.Description = err; UpdateButton.Content = "Check now"; }
        else if (u.D("checked_at") > 0)
        {
            UpdateCard.Description = $"Up to date. Checked {DateTimeOffset.FromUnixTimeSeconds((long)u.D("checked_at")).LocalDateTime:g}.";
            UpdateButton.Content = "Check now";
        }
        else { UpdateCard.Description = "Checks once a day."; UpdateButton.Content = "Check now"; }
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

    // ---------- USB devices ----------
    async void UsbRefresh_Click(object s, RoutedEventArgs e) => await RefreshUsb();
    async Task RefreshUsb()
    {
        UsbCard.IsExpanded = true;
        UsbCard.Items.Clear();
        UsbMessage.Text = "Looking for Apple USB devices.";
        var r = await Api.Get("/api/usb/devices", Api.Slow);
        if (r.Offline) { UsbMessage.Text = "Couldn't list USB devices."; return; }
        if (!r.Ok) { UsbMessage.Text = r.Error ?? "USB support is unavailable."; return; }
        var devices = r.Json.A("devices").Items().ToList();
        UsbMessage.Text = devices.Count == 0 ? "No iPhone, iPad or USB Bluetooth adapter found." : "";
        foreach (var d in devices)
        {
            static string Hex(int n) => n.ToString("x4");
            int vendor = d.I("vendor", 0x05ac), product = d.I("product");
            bool attached = d.B("attached");
            var button = new Button { Content = attached ? "Disconnect" : "Connect" };
            var bus = d.I("bus"); var address = d.I("address");
            button.Click += async (_, _) =>
            {
                button.IsEnabled = false;
                var res = await Api.Post(attached ? "/api/usb/detach" : "/api/usb/attach", $"{bus} {address} {product} {vendor}", Api.Slow);
                if (!res.Ok) Ui.Toast(res.Offline ? Wsm.NoService : res.Error ?? "Couldn't change USB connection.", InfoBarSeverity.Error);
                await RefreshUsb();
            };
            UsbCard.Items.Add(new SettingsCard
            {
                Header = d.S("kind") == "bluetooth" ? "Bluetooth adapter" : "Apple device",
                Description = $"{Hex(vendor)}:{Hex(product)} · {bus}:{address}" + (attached ? " · connected to macOS" : ""),
                Content = button,
            });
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
