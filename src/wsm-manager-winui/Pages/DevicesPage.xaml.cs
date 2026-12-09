using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// GET/POST /api/settings/second-display; GET /api/usb/devices, POST /api/usb/attach and /api/usb/detach ("bus address product vendor").
public sealed partial class DevicesPage : Page
{
    bool rendering;

    public DevicesPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await RefreshSecond();

    // ---------- second Mac display ----------
    async Task RefreshSecond()
    {
        var r = await Api.Get("/api/settings/second-display");
        if (r.Json.N("settings") is not JsonObject st) { SecondCard.IsEnabled = false; return; }
        SecondCard.IsEnabled = true;
        rendering = true; SecondSwitch.IsOn = st.B("enabled"); rendering = false;
    }
    async void Second_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        SecondSwitch.IsEnabled = false;
        var r = await Api.Post("/api/settings/second-display", new JsonObject { ["enabled"] = SecondSwitch.IsOn });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        else SecondCard.Description = "Saved. Shut macOS down, then open any Mac app to apply it.";
        SecondSwitch.IsEnabled = true;
        await RefreshSecond();
    }

    // ---------- USB devices: listing can take a while, so only on request ----------
    async void UsbRefresh_Click(object s, RoutedEventArgs e) => await RefreshUsb();
    async Task RefreshUsb()
    {
        UsbRefresh.IsEnabled = false;
        UsbCard.IsExpanded = true;
        UsbCard.Items.Clear();
        UsbMessage.Text = "Looking for Apple USB devices.";
        try
        {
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
                var kind = d.S("kind") switch { "bluetooth" => "Bluetooth adapter", "camera" => "USB camera", _ => "Apple device" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(button, $"{button.Content} {kind} {bus}:{address}");
                button.Click += async (_, _) =>
                {
                    button.IsEnabled = false;
                    var res = await Api.Post(attached ? "/api/usb/detach" : "/api/usb/attach", $"{bus} {address} {product} {vendor}", Api.Slow);
                    if (!res.Ok) Ui.Toast(res.Offline ? Wsm.NoService : res.Error ?? "Couldn't change the USB connection.", InfoBarSeverity.Error);
                    await RefreshUsb();
                };
                UsbCard.Items.Add(new SettingsCard
                {
                    Header = kind,
                    Description = $"{Hex(vendor)}:{Hex(product)} · {bus}:{address}" + (attached ? " · connected to macOS" : ""),
                    Content = button,
                });
            }
        }
        finally { UsbRefresh.IsEnabled = true; }
    }
}
