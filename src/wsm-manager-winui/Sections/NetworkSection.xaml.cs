using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// A section of the Files & Network page (Pages/FilesNetworkPage.xaml.cs).
// GET /api/net/status; POST /api/net/mode { mode, adapter }, /api/net/forward { host, guest, proto, bind, label },
// /api/net/forward/remove { proto, host }, /api/net/test. A daemon without them shows "Not available".
public sealed partial class NetworkSection : UserControl, ISection
{
    bool rendering;
    JsonNode? net;
    string shownMode = "";          // "bridged" before an adapter is picked shows the picker without saving

    public NetworkSection() => InitializeComponent();
    public async void Shown() => await Refresh();
    public void Hidden() { }

    async Task Refresh()
    {
        var r = await Api.Get("/api/net/status");
        if (r.Offline || r.Json.Bn("ok") != true)
        {
            net = null;
            Group.Visibility = Visibility.Collapsed;
            // Unanswered: WSM is starting (the header says so) and this page reloads when it answers.
            Unavailable.Message = "This version of WSM's background service has no network settings. Update WSM.";
            Unavailable.IsOpen = !r.Offline;
            return;
        }
        net = r.Json;
        shownMode = net.S("mode") ?? "nat";
        Unavailable.IsOpen = false;
        Group.Visibility = Visibility.Visible;
        Render();
        await RefreshWake();
    }

    // GET /api/wake { requests, rules, pending }; POST /api/wake/decide "<id> allow-once|allow|deny",
    // /api/wake/rule "remove <port> <who>". Hidden when the daemon has no wake gateway.
    async Task RefreshWake()
    {
        var r = await Api.Get("/api/wake");
        var show = r.Json.N("requests") != null ? Visibility.Visible : Visibility.Collapsed;
        WakeHeader.Visibility = WakeCard.Visibility = RulesCard.Visibility = show;
        if (show == Visibility.Collapsed) return;

        WakeCard.Items.Clear();
        var waiting = r.Json.A("requests").Items().Where(q => q.S("state") == "pending").ToList();
        if (waiting.Count == 0) WakeCard.Items.Add(new SettingsCard { Header = "Nothing is waiting" });
        foreach (var q in waiting)
        {
            int id = q.I("id"), ago = q.I("ago_s");
            string who = q.S("who") ?? "", app = q.S("app") is { Length: > 0 } a ? a : $"port {q.I("port")}";
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
            foreach (var (text, mode) in new[] { ("Allow once", "allow-once"), ("Always allow", "allow"), ("Deny", "deny") })
            {
                var b = new Button { Content = text };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(b, $"{text}: {who}, {app}");
                b.Click += async (_, _) =>
                {
                    buttons.IsHitTestVisible = false;
                    var res = await Api.Post("/api/wake/decide", $"{id} {mode}");
                    if (!res.Ok) Ui.Fail(res, res.Error ?? "Couldn't save the answer.");
                    await RefreshWake();
                };
                buttons.Children.Add(b);
            }
            var when = ago < 90 ? "just now" : ago < 5400 ? $"{ago / 60} min ago" : $"{ago / 3600} h ago";
            WakeCard.Items.Add(new SettingsCard { Header = $"{who} wants {app}", Description = $"Last tried {when}", Content = buttons });
        }

        RulesCard.Items.Clear();
        var rules = r.Json.A("rules").Items().ToList();
        if (rules.Count == 0) RulesCard.Items.Add(new SettingsCard { Header = "No rules yet" });
        foreach (var rule in rules)
        {
            int port = rule.I("port");
            string who = rule.S("who") ?? "";
            var remove = new Button { Content = "Remove" };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, $"Remove rule for {who}, port {port}");
            remove.Click += async (_, _) =>
            {
                remove.IsEnabled = false;
                var res = await Api.Post("/api/wake/rule", $"remove {port} {who}");
                if (!res.Ok) Ui.Fail(res, res.Error ?? "Couldn't remove the rule.");
                await RefreshWake();
            };
            var verdict = rule.B("allow") ? rule.B("once") ? "Allowed for a few minutes" : "Always allowed" : "Denied";
            RulesCard.Items.Add(new SettingsCard { Header = who, Description = $"{verdict} · port {port}", Content = remove });
        }
    }
    async void WakeRefresh_Click(object s, RoutedEventArgs e) => await RefreshWake();

    static string Kind(JsonNode a) => a.S("kind") switch { "wifi" => "Wi-Fi", "ethernet" => "Ethernet", var k => k ?? "" };

    void Render()
    {
        var n = net!;
        rendering = true;
        try
        {
            ModeBox.SelectedItem = ModeBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == shownMode);
            bool bridged = shownMode == "bridged";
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
            AdapterCard.Note(chosen == null ? "Pick the one connected to your router." : chosen.S("kind") == "wifi" ? "Wi-Fi shares this PC's address (IPv4 only)." : null);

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
            DrawDiagram(n, running, applied, lan, nat, bridge);

            // forwards
            FwdCard.Items.Clear();
            var forwards = n.A("forwards").Items().ToList();
            if (forwards.Count == 0)
                FwdCard.Items.Add(new SettingsCard { Header = "No forwards yet" });
            foreach (var f in forwards)
            {
                string proto = f.S("proto") ?? "tcp"; int host = f.I("host");
                var remove = new Button { Content = "Remove" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, $"Remove forward {proto} {host}");
                remove.Click += async (_, _) =>
                {
                    remove.IsEnabled = false;
                    var res = await Api.Post("/api/net/forward/remove", new JsonObject { ["proto"] = proto, ["host"] = host });
                    if (!res.Ok) Ui.Fail(res, res.Error ?? "Couldn't remove the forward.");
                    await Refresh();
                };
                var card = new SettingsCard { Header = $"{proto.ToUpperInvariant()} {(f.S("bind") == "0.0.0.0" ? "network" : "this PC")} :{host} → Mac :{f.I("guest")}", Content = remove };
                if (f.S("label") is { Length: > 0 } l) card.Description = l;
                FwdCard.Items.Add(card);
            }
        }
        finally { rendering = false; }
    }

    // Mac, then NAT on this PC or a LAN address on the chosen adapter, then this PC.
    void DrawDiagram(JsonNode n, bool running, string? applied, string? lan, string? nat, JsonNode? bridge)
    {
        bool bridged = (applied ?? shownMode) == "bridged";
        bool lanUp = bridged && !string.IsNullOrEmpty(lan);
        string label, tone, glyph = "";
        if (!running) { label = "macOS is off"; tone = "neutral"; }
        else if (bridged && !lanUp) { label = bridge.B("running") ? "Waiting for an address" : "LAN not connected"; tone = bridge.B("running") ? "busy" : "bad"; }
        else { label = "Connected"; tone = "good"; glyph = "\uE839"; }
        NetBadge.Set(label, tone, glyph);
        if (running && bridged && lanUp && bridge.B("running")) ToolTipService.SetToolTip(NetBadge, $"{bridge.I("to_wire")} frames out, {bridge.I("to_guest")} in");

        ModeBadge.Set(bridged ? "LAN address" : "NAT", "accent", bridged ? "\uE839" : "\uE72E");
        ModeBadge.Visibility = Visibility.Visible;

        Diagram.Children.Clear(); Diagram.ColumnDefinitions.Clear();
        foreach (var w in new[] { GridLength.Auto, new GridLength(1, GridUnitType.Star), GridLength.Auto, new GridLength(1, GridUnitType.Star), GridLength.Auto })
            Diagram.ColumnDefinitions.Add(new ColumnDefinition { Width = w });
        var adapter = n.A("adapters").Items().FirstOrDefault(a => a.S("id") == n.S("adapter"));
        bool wifi = adapter.S("kind") == "wifi";
        AdapterBadge.Visibility = bridged && adapter != null ? Visibility.Visible : Visibility.Collapsed;
        if (adapter != null) AdapterBadge.Set(adapter.S("name") ?? "Adapter", adapter.B("up") ? "neutral" : "bad", wifi ? "\uE701" : "\uE839");
        var linkTone = !running ? "off" : tone;
        var parts = new FrameworkElement[]
        {
            Vis.Node("\uE7F8", "Mac", bridged ? lan ?? nat : nat, running, out _),
            Vis.Link(linkTone),
            bridged ? Vis.Node("\uE839", "LAN address", adapter?.S("name"), lanUp, out _)
                    : Vis.Node("\uE72E", "NAT", "private", running, out _),
            Vis.Link(linkTone),
            Vis.Node("\uE977", "This PC", null, true, out _),
        };
        for (int i = 0; i < parts.Length; ++i) { Grid.SetColumn(parts[i], i); Diagram.Children.Add(parts[i]); }
    }

    async Task SetMode(string mode, string adapter)
    {
        var r = await Api.Post("/api/net/mode", new JsonObject { ["mode"] = mode, ["adapter"] = adapter });
        if (!r.Ok) Ui.Fail(r, r.Error ?? "Couldn't change the network mode.");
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
        if (!r.Ok) { FwdMessage(r.Offline ? Wsm.Waiting : r.Error ?? "Couldn't add the forward."); return; }
        FwdMessage(bind == "0.0.0.0" ? "Added. Windows may ask to allow QEMU through the firewall; allow it on private networks." : "Added.");
        FwdHost.Text = FwdGuest.Text = FwdLabel.Text = "";
        await Refresh();
    }

    // Command palette: "Test network connection", "Add a port forward".
    public void RunTest() => Test_Click(this, new RoutedEventArgs());
    public void FocusNewForward()
    {
        void Go() { FwdCard.IsExpanded = true; FwdHost.StartBringIntoView(); FwdHost.Focus(FocusState.Programmatic); }
        if (IsLoaded) Go(); else Loaded += (_, _) => DispatcherQueue.TryEnqueue(Go);
    }

    async void Test_Click(object s, RoutedEventArgs e)
    {
        TestButton.IsEnabled = false; TestButton.Content = "Testing";
        TestCard.Items.Clear();
        TestCard.IsExpanded = true;
        var r = await Api.Post("/api/net/test", "", Api.Slow);
        TestButton.IsEnabled = true; TestButton.Content = "Test connection";
        SettingsCard Line(bool ok, string text, string? glyph = null) =>
            new() { Header = text, HeaderIcon = new FontIcon { Glyph = glyph ?? (ok ? "\uE73E" : "\uE711") } };
        if (r.Json.Bn("ok") != true) { TestCard.Items.Add(Line(false, r.Offline ? Wsm.Waiting : r.Error ?? "The test couldn't run.")); return; }
        var checks = r.Json.A("checks").Items().ToList();
        foreach (var c in checks) TestCard.Items.Add(Line(c.B("ok"), (c.S("label") ?? "") + (c.B("ok") ? "" : ": failed")));
        if (r.Json.S("lan_ip") is { Length: > 0 } ip) TestCard.Items.Add(Line(true, "LAN address: " + ip, "\uE946"));
        if (checks.Any(c => !c.B("ok"))) HelpCard.IsExpanded = true;
    }
}
