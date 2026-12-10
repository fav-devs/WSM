using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Pages;

// Virtual devices shared with Windows (docs/virtual-devices.md):
//   GET/POST /api/settings/devices   {bus, audio{enabled,output,input}, camera{mode,device,transfer}, wifi_status,
//                                     input{enabled,rules[{match,forward}]}, usb_remember[], status{bus_open,session,last_error,devices[]}}
//   GET /api/devices/endpoints       {outputs[{name,default}], inputs[...], cameras[{name}], mic_denied, camera_denied}
//   GET /api/devices/usb, POST /api/devices/usb/give|return|choice  (the dedicated USB device flow)
// POST bodies carry only what changed; wsmd merges them. Audio, camera and Wi-Fi apply at the next macOS start,
// input rules and USB choices at once.
public sealed partial class DevicesPage
{
    JsonNode? virt;                  // the last GET /api/settings/devices
    bool endpointsLoaded;

    static readonly string[] Kinds = { "gamepad", "keyboard", "mouse" };
    // The defaults wsmd uses when no rule matches (input/policy.hpp default_forward).
    static string DefaultForward(string kind) => kind == "gamepad" ? "focused" : "off";

    async Task RefreshVirtual()
    {
        var r = await Api.Get("/api/settings/devices");
        bool known = r.Ok && r.Json.N("audio") is JsonObject;
        VirtualPanel.Visibility = UsbDedCard.Visibility = CameraCard.Visibility = known ? Visibility.Visible : Visibility.Collapsed;
        CameraSoonCard.Visibility = known ? Visibility.Collapsed : Visibility.Visible;
        if (!known) return;
        virt = r.Json;
        var audio = virt.N("audio"); var camera = virt.N("camera"); var input = virt.N("input"); var status = virt.N("status");
        rendering = true;
        try
        {
            AudioSwitch.IsOn = audio.B("enabled");
            InputSwitch.IsOn = input.B("enabled");
            WifiSwitch.IsOn = virt.B("wifi_status");
            Select(CameraModeBox, camera.S("mode") ?? "off");
            var rules = input.A("rules").Items().ToList();
            foreach (var box in new[] { PadBox, KeyboardBox, MouseBox })
            {
                var kind = (string)box.Tag;
                var rule = rules.FirstOrDefault(x => x.S("match")?.ToLowerInvariant() == kind);
                Select(box, rule?.S("forward") ?? DefaultForward(kind));
            }
            var single = rules.Where(x => !Kinds.Contains(x.S("match")?.ToLowerInvariant() ?? "")).ToList();
            InputRulesCard.Visibility = single.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
            InputRulesText.Text = string.Join("\n", single.Select(x => $"{x.S("match")}: {ForwardLabel(x.S("forward"))}")) +
                                  "\nThese come first. Change them in wsm.toml ([devices.input]).";
        }
        finally { rendering = false; }

        bool any = virt.B("bus") || audio.B("enabled") || camera.S("mode") == "extension" || virt.B("wifi_status") || input.B("enabled");
        if (status.B("session")) BusBadge.Set("Connected", "good", "");
        else if (status.B("bus_open")) BusBadge.Set("Waiting for macOS", "busy", "");
        else if (any) BusBadge.Set("Starts with macOS", "neutral", "");
        else BusBadge.Set("Off", "neutral", "");
        var lines = status.A("devices").Items().Select(x => x.GetValue<string>()).ToList();
        if (status.S("last_error") is { Length: > 0 } err) lines.Add(err);
        ToolTipService.SetToolTip(BusBadge, lines.Count > 0 ? string.Join("\n", lines) : null);

        if (!endpointsLoaded) await RefreshEndpoints();
        else { FillNames(AudioOutBox, null, audio.S("output") ?? "default", ("Windows default", "default")); FillNames(AudioInBox, null, audio.S("input") ?? "default", ("Windows default", "default"), ("No microphone", "off")); FillNames(CameraDeviceBox, null, camera.S("device") ?? "default", ("Windows default", "default")); }
    }

    // Device names for the pickers. Listing cameras can take a second, so it is done once per visit.
    async Task RefreshEndpoints()
    {
        var r = await Api.Get("/api/devices/endpoints", Api.Slow);
        endpointsLoaded = r.Ok;
        var audio = virt.N("audio"); var camera = virt.N("camera");
        static IEnumerable<string> Names(JsonNode? a) => a.Items().Select(x => x.S("name") ?? "").Where(n => n.Length > 0);
        FillNames(AudioOutBox, r.Ok ? Names(r.Json.A("outputs")) : null, audio.S("output") ?? "default", ("Windows default", "default"));
        FillNames(AudioInBox, r.Ok ? Names(r.Json.A("inputs")) : null, audio.S("input") ?? "default", ("Windows default", "default"), ("No microphone", "off"));
        FillNames(CameraDeviceBox, r.Ok ? Names(r.Json.A("cameras")) : null, camera.S("device") ?? "default", ("Windows default", "default"));
        AudioMicBadge.Visibility = r.Json.B("mic_denied") ? Visibility.Visible : Visibility.Collapsed;
        CameraBlockedBadge.Visibility = r.Json.B("camera_denied") ? Visibility.Visible : Visibility.Collapsed;
    }

    // Fills a picker: the fixed choices, the devices Windows has, and the saved one if it is not plugged in.
    // names == null keeps the device items already there (only the selection is updated).
    void FillNames(ComboBox box, IEnumerable<string>? names, string saved, params (string Label, string Tag)[] fixedItems)
    {
        rendering = true;
        try
        {
            if (names != null)
            {
                box.Items.Clear();
                foreach (var (label, tag) in fixedItems) box.Items.Add(new ComboBoxItem { Content = label, Tag = tag });
                foreach (var n in names.Distinct()) box.Items.Add(new ComboBoxItem { Content = n, Tag = n });
            }
            else if (box.Items.Count == 0)
            {
                foreach (var (label, tag) in fixedItems) box.Items.Add(new ComboBoxItem { Content = label, Tag = tag });
            }
            if (!box.Items.OfType<ComboBoxItem>().Any(i => i.Tag as string == saved))
                box.Items.Add(new ComboBoxItem { Content = $"{saved} (not connected)", Tag = saved });
            Select(box, saved);
        }
        finally { rendering = false; }
    }

    static void Select(ComboBox box, string tag) =>
        box.SelectedItem = box.Items.OfType<ComboBoxItem>().FirstOrDefault(i => i.Tag as string == tag) ?? box.Items.OfType<ComboBoxItem>().FirstOrDefault();
    static string? Selected(ComboBox box) => (box.SelectedItem as ComboBoxItem)?.Tag as string;
    static string ForwardLabel(string? f) => f switch { "always" => "always", "focused" => "while WSM is in front", _ => "off" };

    async Task SaveVirtual(JsonObject patch, Control source, bool restart, string done)
    {
        source.IsEnabled = false;
        var r = await Api.Post("/api/settings/devices", patch);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't change the setting.", InfoBarSeverity.Error);
        else
        {
            // A setting that needs the bus also needs it in QEMU: true at once only when macOS already has it.
            bool needsStart = restart || !virt.N("status").B("bus_open");
            if (needsStart) RestartBadge.Visibility = Visibility.Visible;
            Ui.Toast(needsStart ? done + " Restart macOS to use it." : done, InfoBarSeverity.Success);
        }
        source.IsEnabled = true;
        await RefreshVirtual();
    }

    async void Audio_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        if (AudioSwitch.IsOn && MicSwitch.IsOn && Selected(AudioInBox) != "off")
            Ui.Toast("macOS will have two microphones. Turn off \"Microphone for macOS\" below, or choose No microphone here.", InfoBarSeverity.Warning);
        await SaveVirtual(new JsonObject { ["audio"] = new JsonObject { ["enabled"] = AudioSwitch.IsOn } }, AudioSwitch, true,
                          AudioSwitch.IsOn ? "WSM Speakers and Microphone on." : "WSM Speakers and Microphone off.");
    }
    async void AudioOut_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || Selected(AudioOutBox) is not string v) return;
        await SaveVirtual(new JsonObject { ["audio"] = new JsonObject { ["output"] = v } }, AudioOutBox, true, "Speaker saved.");
    }
    async void AudioIn_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || Selected(AudioInBox) is not string v) return;
        await SaveVirtual(new JsonObject { ["audio"] = new JsonObject { ["input"] = v } }, AudioInBox, true, "Microphone saved.");
    }

    async void CameraMode_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || Selected(CameraModeBox) is not string v) return;
        if (v == "extension" && !await Ui.Confirm("Use the camera extension?",
                "This needs the WSM Camera app installed in macOS and its camera extension allowed. On a Mac VM that usually means " +
                "turning System Integrity Protection off, or an extension signed by a registered developer. USB webcam needs nothing in macOS.",
                "Use the extension"))
        {
            Select(CameraModeBox, virt.N("camera").S("mode") ?? "off");
            return;
        }
        await SaveVirtual(new JsonObject { ["camera"] = new JsonObject { ["mode"] = v } }, CameraModeBox, true,
                          v == "off" ? "Webcam off." : "Webcam on.");
    }
    async void CameraDevice_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || Selected(CameraDeviceBox) is not string v) return;
        await SaveVirtual(new JsonObject { ["camera"] = new JsonObject { ["device"] = v } }, CameraDeviceBox, true, "Camera saved.");
    }

    async void Input_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        await SaveVirtual(new JsonObject { ["input"] = new JsonObject { ["enabled"] = InputSwitch.IsOn } }, InputSwitch, false,
                          InputSwitch.IsOn ? "Sharing input devices." : "Input devices no longer shared.");
    }
    // The three kind rules go after the per-device rules from wsm.toml (first match wins), which are kept as they are.
    async void InputKind_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || s is not ComboBox box) return;
        var rules = new JsonArray();
        foreach (var x in virt.N("input").A("rules").Items())
            if (!Kinds.Contains(x.S("match")?.ToLowerInvariant() ?? ""))
                rules.Add(new JsonObject { ["match"] = x.S("match"), ["forward"] = x.S("forward") });
        foreach (var b in new[] { PadBox, KeyboardBox, MouseBox })
            rules.Add(new JsonObject { ["match"] = (string)b.Tag, ["forward"] = Selected(b) ?? DefaultForward((string)b.Tag) });
        if ((string)box.Tag != "gamepad" && Selected(box) != "off")
            Ui.Toast("While WSM is in front, this device reaches macOS twice (through the window and directly). Use Always only for a device you keep for macOS.", InfoBarSeverity.Warning);
        await SaveVirtual(new JsonObject { ["input"] = new JsonObject { ["rules"] = rules } }, box, false, "Saved.");
    }

    async void Wifi_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        await SaveVirtual(new JsonObject { ["wifi_status"] = WifiSwitch.IsOn }, WifiSwitch, true,
                          WifiSwitch.IsOn ? "Wi-Fi status on." : "Wi-Fi status off.");
    }

    // ---------- devices for macOS only: owner windows -> detaching -> mac -> returning -> windows ----------
    async void UsbDedRefresh_Click(object s, RoutedEventArgs e) => await RefreshDedicated();
    async Task RefreshDedicated()
    {
        UsbDedRefresh.IsEnabled = false;
        UsbDedCard.IsExpanded = true;
        try
        {
            var r = await Api.Get("/api/devices/usb", Api.Slow);
            UsbDedCard.Items.Clear();
            if (!r.Ok)
            {
                UsbDedMessage.Text = r.Offline ? Wsm.NoService : r.Error ?? "Couldn't list USB devices. USB sharing needs the UsbDk driver.";
                UsbDedBadge.Set("Unavailable", "bad"); UsbDedBadge.Visibility = Visibility.Visible;
                return;
            }
            bool running = r.Json.B("vm_running");
            var devices = r.Json.A("devices").Items().ToList();
            int inMac = devices.Count(d => d.S("owner") == "mac");
            UsbDedBadge.Set(inMac > 0 ? $"{inMac} in macOS" : $"{devices.Count} found", inMac > 0 ? "good" : "neutral", inMac > 0 ? "" : "");
            UsbDedBadge.Visibility = Visibility.Visible;
            UsbDedMessage.Text = devices.Count == 0 ? "No USB devices found." :
                                 running ? "Devices marked Always macOS go to macOS each time it starts, unless WSM would have to ask first." :
                                 "Start macOS to give it a device. Choices are remembered.";
            foreach (var d in devices) UsbDedCard.Items.Add(DedicatedCard(d, running));
        }
        finally { UsbDedRefresh.IsEnabled = true; }
    }

    SettingsCard DedicatedCard(JsonNode d, bool running)
    {
        string key = d.S("key") ?? "", owner = d.S("owner") ?? "windows";
        var warnings = d.A("warnings").Items().ToList();
        bool refused = warnings.Any(w => w.S("level") == "refuse");
        string roles = string.Join(", ", d.A("roles").Items().Select(x => x.GetValue<string>()));
        string name = d.S("name") is { Length: > 0 } n ? n : "USB device";

        var choice = new ComboBox { MinWidth = 150 };
        foreach (var (label, tag) in new[] { ("Ask", "ask"), ("Always macOS", "mac"), ("Keep in Windows", "windows") })
            choice.Items.Add(new ComboBoxItem { Content = label, Tag = tag });
        Select(choice, d.S("choice") ?? "ask");
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(choice, $"When macOS starts: {name}");
        choice.SelectionChanged += async (_, _) =>
        {
            if (Selected(choice) is not string c) return;
            choice.IsEnabled = false;
            var res = await Api.Post("/api/devices/usb/choice", new JsonObject { ["key"] = key, ["choice"] = c });
            if (!res.Ok) Ui.Toast(res.Offline ? Wsm.NoService : res.Error ?? "Couldn't save the choice.", InfoBarSeverity.Error);
            choice.IsEnabled = true;
        };

        bool inMac = owner == "mac", busy = owner is "detaching" or "returning";
        var button = new Button { Content = inMac ? "Return to Windows" : "Give to macOS", IsEnabled = !busy && running && !(refused && !inMac) };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(button, $"{button.Content}: {name}");
        button.Click += async (_, _) =>
        {
            button.IsEnabled = false;
            var res = await Api.Post(inMac ? "/api/devices/usb/return" : "/api/devices/usb/give", new JsonObject { ["key"] = key, ["force"] = false }, Api.Slow);
            if (!inMac && res.Json.B("needs_confirmation"))
            {
                var text = string.Join("\n\n", warnings.Where(w => w.S("level") == "confirm").Select(w => w.S("text")));
                if (await Ui.Confirm($"Give {name} to macOS?", (text.Length > 0 ? text : res.Error ?? "") + "\n\nWindows can't use it until macOS returns it.", "Give it anyway", destructive: true))
                    res = await Api.Post("/api/devices/usb/give", new JsonObject { ["key"] = key, ["force"] = true }, Api.Slow);
                else { await RefreshDedicated(); return; }
            }
            if (!res.Ok) Ui.Toast(res.Offline ? Wsm.NoService : res.Error ?? "Couldn't move the device.", InfoBarSeverity.Error);
            await RefreshDedicated();
        };

        var (badgeText, tone, glyph) = owner switch
        {
            "mac" => ("In macOS", "good", ""),
            "detaching" => ("Moving to macOS", "busy", ""),
            "returning" => ("Returning", "busy", ""),
            _ => ("In Windows", "neutral", ""),
        };
        var desc = $"{d.S("id")}{(roles.Length > 0 ? " · " + roles : "")}";
        if (warnings.Count > 0) desc += "\n" + string.Join("\n", warnings.Select(w => (w.S("level") == "refuse" ? "Not possible: " : "") + w.S("text")));
        if (d.S("error") is { Length: > 0 } err) desc += "\n" + err;
        return new SettingsCard
        {
            Header = name,
            Description = desc,
            HeaderIcon = new FontIcon { Glyph = roles.Contains("bluetooth") ? "" : roles.Contains("audio") ? "" : roles.Contains("camera") ? "" : "" },
            Content = new StackPanel
            {
                Orientation = Orientation.Horizontal, Spacing = 12, Children =
                {
                    new Badge { Text = badgeText, Tone = tone, Glyph = glyph },
                    choice,
                    button,
                }
            },
        };
    }
}
