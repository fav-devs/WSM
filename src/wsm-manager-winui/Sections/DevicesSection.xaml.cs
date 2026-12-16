using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// A section of the Devices & Notifications page (Pages/DevicesNotificationsPage.xaml.cs).
// GET/POST /api/settings/second-display, /api/settings/canvas-display; GET /api/usb/devices, POST /api/usb/attach and /api/usb/detach ("bus address product vendor").
public sealed partial class DevicesSection : UserControl, ISection
{
    bool rendering;

    public DevicesSection() => InitializeComponent();
    public async void Shown() => await Task.WhenAll(RefreshSecond(), RefreshCanvas(), RefreshMic(), RefreshVirtual(), RefreshMacDisplay());   // RefreshVirtual: DevicesSection.Virtual.cs
    public void Hidden() { }

    // ---------- Mac display resolution: GET/POST /api/vm/guest-display {setting:{mode}, resolved, current, restart_required} ----------
    async Task RefreshMacDisplay()
    {
        var r = await Api.Get("/api/vm/guest-display");
        if (r.Json.N("setting") is not JsonObject st) { MacDisplayCard.Visibility = Visibility.Collapsed; return; }
        MacDisplayCard.Visibility = Visibility.Visible;
        var mode = st.S("mode") ?? "auto";
        rendering = true;
        foreach (var o in MacDisplayMode.Items)
            if (o is ComboBoxItem c && (string)c.Tag == mode) MacDisplayMode.SelectedItem = c;
        rendering = false;
        var res = r.Json.N("resolved"); var cur = r.Json.N("current");
        int rw = res.I("width"), rh = res.I("height"), cw = cur.I("width"), ch = cur.I("height");
        MacDisplayNow.Text = rw > 0 ? $"{rw} x {rh}" : "1920 x 1080";
        if (cw > 0 && (cw != rw || ch != rh)) MacDisplayNow.Text += $" (now {cw} x {ch})";
        MacDisplayBadge.Visibility = r.Json.B("restart_required") ? Visibility.Visible : Visibility.Collapsed;
    }
    async void MacDisplay_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || MacDisplayMode.SelectedItem is not ComboBoxItem c || (string)c.Tag == "custom") return;
        MacDisplayMode.IsEnabled = false;
        var r = await Api.Post("/api/vm/guest-display", new JsonObject { ["mode"] = (string)c.Tag });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.Waiting : "Couldn't change the setting.", InfoBarSeverity.Error);
        else Ui.Toast("Saved. It applies the next time macOS starts.", InfoBarSeverity.Success);
        MacDisplayMode.IsEnabled = true;
        await RefreshMacDisplay();
    }

    // ---------- microphone: GET/POST /api/settings/audio-input (body on/off) {enabled, windows_consent}. Hidden on an older wsmd. ----------
    async Task RefreshMic()
    {
        var r = await Api.Get("/api/settings/audio-input");
        if (r.Json.Bn("enabled") is not bool on) { MicCard.Visibility = Visibility.Collapsed; return; }
        MicCard.Visibility = Visibility.Visible;
        rendering = true; MicSwitch.IsOn = on; rendering = false;
        MicBadge.Visibility = r.Json.S("windows_consent") == "denied" ? Visibility.Visible : Visibility.Collapsed;
    }
    async void Mic_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        MicSwitch.IsEnabled = false;
        var r = await Lifecycle.Settings.Apply("/api/settings/audio-input", MicSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Fail(r, "Couldn't change the setting.");
        else Ui.Toast(MicSwitch.IsOn ? "Microphone on. Restart macOS to use it." : "Microphone off after macOS restarts.", InfoBarSeverity.Success);
        MicSwitch.IsEnabled = true;
        await RefreshMic();
    }

    // ---------- extra Mac displays for Desktop mode: GET/POST /api/settings/second-display {settings:{mode,count,...}, restart_needed, plan, state} ----------
    async Task RefreshSecond()
    {
        var r = await Api.Get("/api/settings/second-display");
        if (r.Json.N("settings") is not JsonObject st) { SecondCard.Visibility = Visibility.Collapsed; return; }
        SecondCard.Visibility = Visibility.Visible;
        var mode = st.S("mode") ?? "off";
        var count = Math.Clamp(st.I("count", 1), 1, 2).ToString();
        rendering = true;
        foreach (var o in SecondMode.Items) if (o is ComboBoxItem c && (string)c.Tag == mode) SecondMode.SelectedItem = c;
        foreach (var o in SecondCount.Items) if (o is ComboBoxItem c && (string)c.Tag == count) SecondCount.SelectedItem = c;
        rendering = false;
        SecondCount.IsEnabled = mode != "off";
        // "Monitor 2 -> Mac display 2 (1920x1080)" for the plan this PC's monitors give.
        var plan = r.Json.N("plan");
        var mons = plan?.A("monitors").Items().ToList() ?? new();
        var sizes = plan?.A("sizes").Items().ToList() ?? new();
        SecondPlan.Text = mode == "off" || mons.Count == 0 ? (mode == "off" ? "" : "Needs a second monitor") :
            string.Join(", ", mons.Select((m, i) => $"monitor {m.GetValue<int>() + 1} {(i < sizes.Count ? sizes[i].GetValue<string>() : "")}".Trim()));
        SecondBadge.Visibility = r.Json.B("restart_needed") ? Visibility.Visible : Visibility.Collapsed;
    }
    async void Second_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || SecondMode.SelectedItem is not ComboBoxItem m || SecondCount.SelectedItem is not ComboBoxItem n) return;
        SecondMode.IsEnabled = false; SecondCount.IsEnabled = false;
        var r = await Api.Post("/api/settings/second-display", new JsonObject { ["mode"] = (string)m.Tag, ["count"] = int.Parse((string)n.Tag) });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.Waiting : "Couldn't change the setting.", InfoBarSeverity.Error);
        else Ui.Toast((string)m.Tag == "off" ? "Extra Mac displays off. Applies the next time macOS starts." : "Saved. Restart macOS once to add the extra displays.", InfoBarSeverity.Success);
        SecondMode.IsEnabled = true;
        await RefreshSecond();
    }

    // ---------- canvas display (window mode): GET/POST /api/settings/canvas-display {settings:{mode,source,gap}, restart_needed, state} ----------
    async Task RefreshCanvas()
    {
        var r = await Api.Get("/api/settings/canvas-display");
        if (r.Json.N("settings") is not JsonObject st) { CanvasCard.Visibility = Visibility.Collapsed; return; }
        CanvasCard.Visibility = Visibility.Visible;
        var mode = st.S("mode") ?? "off";
        rendering = true;
        foreach (var o in CanvasMode.Items)
            if (o is ComboBoxItem c && (string)c.Tag == mode) CanvasMode.SelectedItem = c;
        rendering = false;
        // "ready", "degraded", ... while window mode runs; nothing while it is off.
        var state = r.Json.N("state") is JsonObject s ? s.S("state") : null;
        CanvasState.Text = mode != "off" && !string.IsNullOrEmpty(state) && state != "off" ? state : "";
        CanvasBadge.Visibility = r.Json.B("restart_needed") ? Visibility.Visible : Visibility.Collapsed;
    }
    async void Canvas_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || CanvasMode.SelectedItem is not ComboBoxItem c) return;
        CanvasMode.IsEnabled = false;
        var r = await Api.Post("/api/settings/canvas-display", new JsonObject { ["mode"] = (string)c.Tag });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.Waiting : "Couldn't change the setting.", InfoBarSeverity.Error);
        else Ui.Toast((string)c.Tag == "off" ? "Canvas display off." : "Saved. Window mode picks it up within a few seconds.", InfoBarSeverity.Success);
        CanvasMode.IsEnabled = true;
        await RefreshCanvas();
    }

    // ---------- USB devices: listing can take a while, so only on request ----------
    async void UsbRefresh_Click(object s, RoutedEventArgs e) => await RefreshUsb();
    async Task RefreshUsb()
    {
        UsbRefresh.IsEnabled = false;
        UsbCard.IsExpanded = true;
        UsbCard.Items.Clear();
        UsbMessage.Text = "Looking for Apple USB devices."; UsbMessage.Visibility = Visibility.Visible;
        try
        {
            var r = await Api.Get("/api/usb/devices", Api.Slow);
            if (r.Offline) { UsbMessage.Text = Wsm.Waiting; UsbBadge.SetWaiting(); UsbBadge.Visibility = Visibility.Visible; return; }
            if (!r.Ok) { UsbMessage.Text = r.Error ?? "USB support is unavailable."; UsbBadge.Set("Unavailable", "bad"); UsbBadge.Visibility = Visibility.Visible; return; }
            var devices = r.Json.A("devices").Items().ToList();
            int inMac = devices.Count(d => d.B("attached"));
            UsbBadge.Set(devices.Count == 0 ? "None found" : inMac > 0 ? $"{inMac} in macOS" : $"{devices.Count} found", inMac > 0 ? "good" : "neutral", inMac > 0 ? "\uE7F8" : "\uE88E");
            UsbBadge.Visibility = Visibility.Visible;
            UsbMessage.Text = devices.Count == 0 ? "No iPhone, iPad or USB Bluetooth adapter found." : "";
            UsbMessage.Visibility = UsbMessage.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
            foreach (var d in devices)
            {
                static string Hex(int n) => n.ToString("x4");
                int vendor = d.I("vendor", 0x05ac), product = d.I("product");
                bool attached = d.B("attached");
                var button = new Button { Content = attached ? "Disconnect" : "Connect" };
                var bus = d.I("bus"); var address = d.I("address");
                var kind = d.S("kind") switch { "bluetooth" => "Bluetooth adapter", "camera" => "USB camera", _ => "Apple device" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(button, $"{button.Content} {kind} {bus}:{address}");
                button.Click += async (_, _) =>
                {
                    button.IsEnabled = false;
                    var res = await Api.Post(attached ? "/api/usb/detach" : "/api/usb/attach", $"{bus} {address} {product} {vendor}", Api.Slow);
                    if (!res.Ok) Ui.Fail(res, res.Error ?? "Couldn't change the USB connection.");
                    await RefreshUsb();
                };
                var card = new SettingsCard
                {
                    Header = kind,
                    HeaderIcon = new FontIcon { Glyph = d.S("kind") switch { "bluetooth" => "\uE702", "camera" => "\uE714", _ => "\uE8EA" } },
                    Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Children =
                    {
                        new Badge { Text = attached ? "In macOS" : "In Windows", Tone = attached ? "good" : "neutral", Glyph = attached ? "\uE7F8" : "\uE977" },
                        button,
                    } },
                };
                ToolTipService.SetToolTip(card, $"{Hex(vendor)}:{Hex(product)} · bus {bus}, address {address}");
                UsbCard.Items.Add(card);
            }
        }
        finally { UsbRefresh.IsEnabled = true; }
    }
}
