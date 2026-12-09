using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// GET /api/net/status; POST /api/net/mode { mode, adapter }, /api/net/forward { host, guest, proto, bind, label },
// /api/net/forward/remove { proto, host }, /api/net/test. A daemon without them shows "Not available".
public sealed partial class NetworkPage : Page
{
    bool rendering;
    JsonNode? net;
    string shownMode = "";          // "bridged" before an adapter is picked shows the picker without saving

    public NetworkPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await Refresh();

    async Task Refresh()
    {
        var r = await Api.Get("/api/net/status");
        if (r.Offline || r.Json.Bn("ok") != true)
        {
            net = null;
            Group.Visibility = Visibility.Collapsed;
            Unavailable.Message = r.Offline ? Wsm.NoService : "This version of WSM's background service has no network settings. Update WSM.";
            Unavailable.IsOpen = true;
            return;
        }
        net = r.Json;
        shownMode = net.S("mode") ?? "nat";
        Unavailable.IsOpen = false;
        Group.Visibility = Visibility.Visible;
        Render();
    }

    static string Kind(JsonNode a) => a.S("kind") switch { "wifi" => "Wi-Fi", "ethernet" => "Ethernet", var k => k ?? "" };

    void Render()
    {
        var n = net!;
        rendering = true;
        try
        {
            ModeBox.SelectedItem = ModeBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == shownMode);
            bool bridged = shownMode == "bridged";
            ModeCard.Description = bridged
                ? "The Mac gets its own address on your network, so phones, other PCs, AirPlay and Bonjour find it."
                : "NAT keeps the Mac private behind this PC. It always works and needs no setup.";
            ModeCard.IsExpanded = bridged;
            AdapterCard.Visibility = bridged ? Visibility.Visible : Visibility.Collapsed;

            var adapters = n.A("adapters").Items().ToList();
            var current = n.S("adapter") ?? "";
            AdapterBox.Items.Clear();
            AdapterBox.Items.Add(new ComboBoxItem { Content = "Choose an adapter", Tag = "" });
            foreach (var a in adapters)
            {
                var name = a.S("name") ?? "";
                var kind = Kind(a);
                var text = name + (kind.Length > 0 && !name.Contains(kind, StringComparison.OrdinalIgnoreCase) ? " · " + kind : "")
                    + (a.B("up") ? "" : " (not connected)") + (a.S("ipv4") is { Length: > 0 } ip ? " · " + ip : "") + (a.S("bridge") == "no" ? " · can't be used" : "");
                AdapterBox.Items.Add(new ComboBoxItem { Content = text, Tag = a.S("id") ?? "", IsEnabled = a.S("bridge") != "no" });
            }
            AdapterBox.SelectedItem = AdapterBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == current) ?? AdapterBox.Items[0];
            var chosen = adapters.FirstOrDefault(a => a.S("id") == current);
            AdapterCard.Description = chosen == null ? "Pick the adapter connected to your router."
                : chosen.S("kind") == "wifi" ? "Wi-Fi shares this PC's address for the Mac." : "The Mac appears on the network as its own device.";

            string title = "", text2 = "";
            if (bridged)
            {
                if (!n.B("npcap")) { title = "Npcap is needed once"; text2 = "Bridging uses Npcap, a free packet driver. Run Install-NetworkBridge.ps1 (docs/networking.md) as administrator, then restart macOS. Until then the Mac keeps using NAT."; }
                else if (chosen?.S("note") is { Length: > 0 } note) { title = chosen.S("kind") == "wifi" ? "Wi-Fi limits" : "Note"; text2 = note; }
                else if (n.S("problem") is { Length: > 0 } p) text2 = p;
            }
            BridgeNotice.Title = title; BridgeNotice.Message = text2; BridgeNotice.IsOpen = text2.Length > 0;
            RestartCard.Visibility = n.B("restart_pending") ? Visibility.Visible : Visibility.Collapsed;

            // connection facts
            var g = n.N("guest");
            string? lan = g.N("lan").S("ip"), nat = g.N("nat").S("ip"), applied = n.S("applied");
            bool running = n.B("running");
            ConnCard.Items.Clear();
            void Fact(string k, string? v, bool mono = false)
            {
                var t = new TextBlock { Text = string.IsNullOrEmpty(v) ? "–" : v, IsTextSelectionEnabled = true, VerticalAlignment = VerticalAlignment.Center };
                if (mono) t.FontFamily = new Microsoft.UI.Xaml.Media.FontFamily("Cascadia Mono, Consolas");
                ConnCard.Items.Add(new SettingsCard { Header = k, Content = t });
            }
            Fact("Mode in use", applied is { Length: > 0 } ? (applied == "bridged" ? "LAN address" : "NAT") : running ? "–" : "macOS is off");
            Fact("Mac address (NAT)", nat, true);
            if (applied == "bridged")
            {
                Fact("Mac address (LAN)", lan ?? n.N("bridge").S("guest_ip"), true);
                Fact("Hardware address (LAN)", g.N("lan").S("mac") ?? n.S("lan_mac"), true);
            }
            Fact("Gateway", g.S("gateway"), true);
            Fact("DNS", g.S("dns"), true);
            Fact("Mac name", g.S("hostname") is { Length: > 0 } h ? h + ".local" : null);
            var bridge = n.N("bridge");
            ConnCard.Description = !running ? "macOS isn't running. Addresses show once it starts."
                : applied == "bridged" && string.IsNullOrEmpty(lan) ? (bridge.B("running") ? "Waiting for the router to give the Mac an address." : "The LAN connection isn't up yet. Check the note above, or test the connection.")
                : applied == "bridged" && bridge.B("running") ? $"Bridge running: {bridge.I("to_wire")} frames out, {bridge.I("to_guest")} in."
                : "Connected.";

            // forwards
            FwdCard.Items.Clear();
            var forwards = n.A("forwards").Items().ToList();
            if (forwards.Count == 0)
                FwdCard.Items.Add(new SettingsCard { Header = "No forwards yet", Description = $"The built-in SSH forward for WSM (port {n.I("ssh_port")}) isn't listed." });
            foreach (var f in forwards)
            {
                string proto = f.S("proto") ?? "tcp"; int host = f.I("host");
                var remove = new Button { Content = "Remove" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, $"Remove forward {proto} {host}");
                remove.Click += async (_, _) =>
                {
                    remove.IsEnabled = false;
                    var res = await Api.Post("/api/net/forward/remove", new JsonObject { ["proto"] = proto, ["host"] = host });
                    if (!res.Ok) Ui.Toast(res.Offline ? Wsm.NoService : res.Error ?? "Couldn't remove the forward.", InfoBarSeverity.Error);
                    await Refresh();
                };
                var card = new SettingsCard { Header = $"{proto.ToUpperInvariant()} {(f.S("bind") == "0.0.0.0" ? "network" : "this PC")} :{host} → Mac :{f.I("guest")}", Content = remove };
                if (f.S("label") is { Length: > 0 } l) card.Description = l;
                FwdCard.Items.Add(card);
            }
        }
        finally { rendering = false; }
    }

    async Task SetMode(string mode, string adapter)
    {
        var r = await Api.Post("/api/net/mode", new JsonObject { ["mode"] = mode, ["adapter"] = adapter });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't change the network mode.", InfoBarSeverity.Error);
        else Ui.Toast(r.Json.B("restart_pending") ? "Saved. Restart macOS to apply." : "Saved. It applies the next time macOS starts.");
        await Refresh();
    }
    async void Mode_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || net == null || ModeBox.SelectedItem is not ComboBoxItem { Tag: string mode } || mode == shownMode) return;
        var adapter = net.S("adapter") ?? "";
        if (mode == "bridged" && adapter.Length == 0)
        {
            // Pick the connected adapter that can carry it when there is exactly one; otherwise show the picker first.
            var ok = net.A("adapters").Items().Where(a => a.B("up") && a.S("bridge") != "no" && a.S("gateway") is { Length: > 0 }).ToList();
            if (ok.Count == 1) adapter = ok[0].S("id") ?? "";
            if (adapter.Length == 0) { shownMode = "bridged"; Render(); return; }
        }
        await SetMode(mode, adapter);
    }
    async void Adapter_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || AdapterBox.SelectedItem is not ComboBoxItem { Tag: string id } || id.Length == 0) return;
        await SetMode("bridged", id);
    }
    async void Restart_Click(object s, RoutedEventArgs e)
    {
        if (!await Ui.Confirm("Restart macOS now?", "Open Mac apps will close. macOS starts again with the new network mode.", "Restart")) return;
        await Wsm.RestartAsync("macOS is restarting.");
        await Refresh();
    }

    void FwdMessage(string t) { FwdMsg.Text = t; FwdMsg.Visibility = t.Length > 0 ? Visibility.Visible : Visibility.Collapsed; }
    async void FwdAdd_Click(object s, RoutedEventArgs e)
    {
        int.TryParse(FwdHost.Text.Trim(), out var host);
        var guestText = FwdGuest.Text.Trim();
        int.TryParse(guestText.Length > 0 ? guestText : FwdHost.Text.Trim(), out var guest);
        if (host is < 1 or > 65535 || guest is < 1 or > 65535) { FwdMessage("Enter ports between 1 and 65535."); FwdHost.Focus(FocusState.Programmatic); return; }
        string proto = (FwdProto.SelectedItem as ComboBoxItem)?.Tag as string ?? "tcp", bind = (FwdBind.SelectedItem as ComboBoxItem)?.Tag as string ?? "127.0.0.1";
        FwdAdd.IsEnabled = false; FwdMessage("");
        var r = await Api.Post("/api/net/forward", new JsonObject { ["host"] = host, ["guest"] = guest, ["proto"] = proto, ["bind"] = bind, ["label"] = FwdLabel.Text.Trim() });
        FwdAdd.IsEnabled = true;
        if (!r.Ok) { FwdMessage(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't add the forward."); return; }
        FwdMessage(bind == "0.0.0.0" ? "Added. Windows may ask to allow QEMU through the firewall; allow it on private networks." : "Added.");
        FwdHost.Text = FwdGuest.Text = FwdLabel.Text = "";
        await Refresh();
    }

    async void Test_Click(object s, RoutedEventArgs e)
    {
        TestButton.IsEnabled = false; TestButton.Content = "Testing";
        TestCard.Items.Clear();
        TestCard.IsExpanded = true;
        var r = await Api.Post("/api/net/test", "", Api.Slow);
        TestButton.IsEnabled = true; TestButton.Content = "Test connection";
        SettingsCard Line(bool ok, string text, string? glyph = null) =>
            new() { Header = text, HeaderIcon = new FontIcon { Glyph = glyph ?? (ok ? "" : "") } };
        if (r.Json.Bn("ok") != true) { TestCard.Items.Add(Line(false, r.Offline ? Wsm.NoService : r.Error ?? "The test couldn't run.")); return; }
        var checks = r.Json.A("checks").Items().ToList();
        foreach (var c in checks) TestCard.Items.Add(Line(c.B("ok"), (c.S("label") ?? "") + (c.B("ok") ? "" : ": failed")));
        if (r.Json.S("lan_ip") is { Length: > 0 } ip) TestCard.Items.Add(Line(true, "LAN address: " + ip, ""));
        if (checks.Any(c => !c.B("ok"))) HelpCard.IsExpanded = true;
    }
}
