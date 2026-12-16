using System.Text.Json.Nodes;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Foundation;
namespace WsmManager.Sections;

// Resources > Performance: now a section of the Resources page (Pages/ResourcesPage.xaml.cs). Live usage tiles, memory and
// CPU cores, share of this PC, sleep when idle, and resource profiles.
public sealed partial class PerformanceSection : UserControl, ISection
{
    static readonly int[] MemChoices = { 4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536 };
    static readonly int[] CpuChoices = { 2, 4, 6, 8, 10, 12, 14, 16 };
    JsonNode? resources;
    bool rendering, profileDirty;
    readonly DispatcherTimer saveTimer = new() { Interval = TimeSpan.FromMilliseconds(700) };

    public PerformanceSection()
    {
        InitializeComponent();
        saveTimer.Tick += async (_, _) => { saveTimer.Stop(); await SaveProfiles(); };
    }
    public async void Shown()
    {
        Wsm.Changed += Render; Wsm.AppsChanged += Render; Profiles.Changed += RenderProfiles; Desk.Changed += Render;
        Render(); RenderProfiles();
        await RefreshResources(); await RefreshHostUse(); await RefreshIdle();
    }
    public async void Hidden()
    {
        Wsm.Changed -= Render; Wsm.AppsChanged -= Render; Profiles.Changed -= RenderProfiles; Desk.Changed -= Render;
        if (saveTimer.IsEnabled) { saveTimer.Stop(); await SaveProfiles(); }    // don't lose a change made just before leaving
    }

    // ---------- live cards ----------
    void Render()
    {
        var vm = Wsm.Vm; var host = Wsm.Host;
        double ram = vm.D("ram_mb"), used = vm.D("working_set_mb");
        MemText.Text = used > 0 ? Fmt.Gb(used) : "–";
        MemSub.Text = ram > 0 ? (used > 0 ? $"of {Fmt.Gb(ram)}" : $"up to {Fmt.Gb(ram)}") : "";
        StateBadge.Set(Wsm.StateLabel, Badge.ToneOf(Wsm.Status.Tone));
        var open = Wsm.Runtime == "ready" ? Wsm.Running.Count : 0;
        AppsBadge.Visibility = Desk.Active ? Visibility.Visible : Visibility.Collapsed;
        AppsBadge.Text = "Mac desktop"; AppsBadge.Glyph = "\uE7F4";
        OpenText.Text = Wsm.Runtime == "ready" ? open.ToString() : "–";
        OpenLabel.Text = open == 1 ? "Open app" : "Open apps";
        DrawSpark();
        UptimeText.Text = vm.D("uptime_ms") > 0 && Wsm.Runtime != "stopped" ? "Up " + Fmt.Uptime(vm.D("uptime_ms")).Replace("Under", "under") : "Not running";
        GpuText.Text = vm.S("compositor_gpu") is { Length: > 0 } g ? g : "–";
        DrawCores();
        if (host.D("total_ram_mb") is var total && total > 0)
        {
            var usedH = total - host.D("avail_ram_mb");
            var mac = Math.Min(usedH, used);
            HostText.Text = Fmt.Gb(usedH);
            HostSub.Text = $"of {Fmt.Gb(total)}" + (host.S("cpu_name") is { Length: > 0 } cpu ? $" · {cpu}" : "");
            BarMac.Width = new GridLength(mac, GridUnitType.Star);
            BarOther.Width = new GridLength(Math.Max(0, usedH - mac), GridUnitType.Star);
            BarFree.Width = new GridLength(Math.Max(0, total - usedH), GridUnitType.Star);
            ToolTipService.SetToolTip(HostBar, $"macOS {Fmt.Gb(mac)}, other programs {Fmt.Gb(usedH - mac)}, free {Fmt.Gb(total - usedH)}");
        }
        else
        {
            HostText.Text = "–"; HostSub.Text = "";
            BarMac.Width = BarOther.Width = new GridLength(0, GridUnitType.Star); BarFree.Width = new GridLength(1, GridUnitType.Star);
        }
    }
    // One square per logical core of this PC; the ones macOS gets are filled.
    int coresDrawn = -1, hostDrawn = -1;
    void DrawCores()
    {
        int given = Wsm.Vm.I("vcpus") is > 0 and var v ? v : resources.I("cpus"), hostCpus = resources.I("host_cpus");
        CpusText.Text = given > 0 ? given.ToString() : "–";
        CpusSub.Text = hostCpus > 0 ? $"of {hostCpus}" : "";
        if (given == coresDrawn && hostCpus == hostDrawn) return;
        coresDrawn = given; hostDrawn = hostCpus;
        CoreGrid.Children.Clear();
        for (int i = 0; i < Math.Max(hostCpus, given); ++i)
            CoreGrid.Children.Add(new Microsoft.UI.Xaml.Shapes.Rectangle
            {
                Width = 14, Height = 14, RadiusX = 3, RadiusY = 3, StrokeThickness = 1,
                Fill = Vis.Res(i < given ? "AccentFillColorDefaultBrush" : "ControlFillColorSecondaryBrush"),
                Stroke = Vis.Res(i < given ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush"),
            });
    }
    void Spark_SizeChanged(object s, SizeChangedEventArgs e) => DrawSpark();
    void DrawSpark()
    {
        var pts = new Microsoft.UI.Xaml.Media.PointCollection();
        var area = new Microsoft.UI.Xaml.Media.PointCollection();
        double w = SparkHost.ActualWidth, h = SparkHost.ActualHeight, max = Math.Max(Wsm.Vm.D("ram_mb"), 1);
        var hist = Wsm.MemHistory;
        if (w > 0 && hist.Count > 1)
        {
            for (int i = 0; i < hist.Count; ++i)
                pts.Add(new Point(w * i / (Wsm.MaxSamples - 1) + w * (Wsm.MaxSamples - hist.Count) / (Wsm.MaxSamples - 1), h - 1 - (h - 2) * Math.Min(1, hist[i] / max)));
            area.Add(new Point(pts[0].X, h));
            foreach (var pt in pts) area.Add(pt);
            area.Add(new Point(pts[^1].X, h));
        }
        Spark.Points = pts;
        SparkEmpty.Visibility = hist.Count > 1 ? Visibility.Collapsed : Visibility.Visible;
        SparkArea.Points = area;
    }

    // ---------- memory and CPU cores (without profiles) ----------
    async Task RefreshResources()
    {
        var r = (await Api.Get("/api/settings/resources")).Json;
        if (r.I("cpus") <= 0) { ResourcesCard.Visibility = Visibility.Collapsed; return; }
        resources = r;
        rendering = true;
        try
        {
            int mib = r.I("memory_mib"), cpus = r.I("cpus");
            MemBox.Items.Clear(); CpuBox.Items.Clear();
            foreach (var m in MemChoices.Append(mib).Distinct().Where(m => m >= 4096 && (m <= r.I("max_mib") || m == mib)).OrderBy(m => m))
                MemBox.Items.Add(new ComboBoxItem { Content = Fmt.GbMib(m) + (m == 5120 ? " (default)" : ""), Tag = m });
            foreach (var c in CpuChoices.Append(cpus).Distinct().Where(c => c >= 2 && (c <= r.I("max_cpus") || c == cpus)).OrderBy(c => c))
                CpuBox.Items.Add(new ComboBoxItem { Content = c + (c == 4 ? " (default)" : ""), Tag = c });
            MemBox.SelectedItem = MemBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (int)i.Tag == mib);
            CpuBox.SelectedItem = CpuBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (int)i.Tag == cpus);
            ApplyButton.IsEnabled = false;
            ResourcesCard.Note(r.I("host_mib") > 0 && r.I("host_cpus") > 0 ? $"This PC has {Fmt.GbMib(r.I("host_mib"))} and {r.I("host_cpus")} cores." : null);
        }
        finally { rendering = false; }
        RenderProfiles();
        DrawCores();
    }
    int Chosen(ComboBox b) => b.SelectedItem is ComboBoxItem { Tag: int v } ? v : 0;
    void Res_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || resources == null) return;
        ApplyButton.IsEnabled = Chosen(MemBox) != resources.I("memory_mib") || Chosen(CpuBox) != resources.I("cpus");
    }
    async void Apply_Click(object s, RoutedEventArgs e)
    {
        ApplyButton.IsEnabled = false;
        var r = await Lifecycle.Settings.Apply("/api/settings/resources", $"{Chosen(CpuBox)} {Chosen(MemBox)}");
        await RefreshResources();
        if (!r.Ok) { Ui.Fail(r, r.Error ?? "Couldn't change the runtime's resources."); return; }
        if (r.Json.B("restart_needed"))
        {
            if (await Ui.Confirm("Restart macOS now?", "The new memory and cores are used after a restart. Open Mac apps will close.", "Restart"))
                await Wsm.RestartAsync("macOS is restarting with the new resources.");
            else Ui.Toast("Saved. The new resources apply the next time macOS starts.");
        }
        else Ui.Toast("Saved.", InfoBarSeverity.Success);
    }

    // ---------- sleep when idle ----------
    // GET/POST /api/settings/host-usage (body: balanced, low or unlimited), applied live to the macOS process.
    // A daemon without it keeps the card hidden.
    async Task RefreshHostUse()
    {
        var r = await Api.Get("/api/settings/host-usage");
        if (r.Offline || r.Json.S("mode") is not { } mode) { HostUseCard.Visibility = Visibility.Collapsed; return; }
        HostUseCard.Visibility = Visibility.Visible;
        rendering = true;
        HostUseBox.SelectedItem = HostUseBox.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == mode);
        rendering = false;
        var j = r.Json;
        bool attached = j.B("attached"), limited = mode != "unlimited";
        HostUseBadge.Visibility = attached && limited ? Visibility.Visible : Visibility.Collapsed;
        if (attached && limited)
        {
            int cap = j.I("cap_pct_of_vcpus");
            if (j.B("background")) HostUseBadge.Set(cap > 0 ? $"Background · {cap}% of cores" : "Background", "neutral", "\uE708");
            else HostUseBadge.Set("Full speed", "good", "\uE945");
        }
        HostUseCard.Note(attached && limited && !j.B("cpu_cap_supported") ? "Windows doesn't allow a CPU cap here: only the priority is lowered." : null);
    }
    async void HostUse_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || HostUseBox.SelectedItem is not ComboBoxItem { Tag: string v }) return;
        var r = await Lifecycle.Settings.Apply("/api/settings/host-usage", v);
        if (!r.Ok) Ui.Fail(r, r.Error ?? "Couldn't change the setting.");
        await RefreshHostUse();
    }

    async Task RefreshIdle()
    {
        var r = await Api.Get("/api/settings/idle-shutdown");
        if (r.Offline) return;
        rendering = true; IdleSwitch.IsOn = r.Json.B("enabled"); if (r.Json.I("minutes") is var mn && mn > 0) IdleMinutes.Value = mn; IdleMinutes.IsEnabled = IdleSwitch.IsOn; rendering = false;
        if (r.Json.D("host_mib") is var h && h > 0 && h <= 8192 && !r.Json.B("enabled"))
            IdleCard.Description = "Recommended on this PC: it has little memory.";
    }
    async void Idle_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        IdleSwitch.IsEnabled = false;
        var on = IdleSwitch.IsOn;
        var r = await Lifecycle.Settings.Apply("/api/settings/idle-shutdown", on ? "on" : "off", SettingWriter.ReadBack(p => Api.Get(p), "/api/settings/idle-shutdown", new() { ["enabled"] = on }));
        if (!r.Ok) Ui.Fail(r, "Couldn't change the setting.");
        IdleSwitch.IsEnabled = true;
        await RefreshIdle();
    }

    async void IdleMinutes_Changed(NumberBox s, NumberBoxValueChangedEventArgs e)
    {
        if (rendering || double.IsNaN(s.Value)) return;
        var m = (int)Math.Clamp(Math.Round(s.Value), 1, 1440);
        var r = await Lifecycle.Settings.Apply("/api/settings/idle-shutdown", "minutes " + m, SettingWriter.ReadBack(p => Api.Get(p), "/api/settings/idle-shutdown", new() { ["minutes"] = m }));
        if (!r.Ok) Ui.Fail(r, "Couldn't change the setting.");
        await RefreshIdle();
    }

    // ---------- resource profiles ----------
    void RenderProfiles()
    {
        var p = Profiles.Status;
        ProfilesSection.Visibility = p == null ? Visibility.Collapsed : Visibility.Visible;
        bool enabled = p.B("enabled");
        ResourcesCard.Visibility = resources != null && !enabled ? Visibility.Visible : Visibility.Collapsed;   // the profiles decide the size then
        if (p == null || profileDirty) return;                    // unsaved changes win over the poll
        rendering = true;
        try
        {
            ProfilesSwitch.IsOn = enabled;
            LeanCard.Visibility = DesktopCard.Visibility = LimitsCard.Visibility = enabled ? Visibility.Visible : Visibility.Collapsed;
            var h = p.N("host");
            foreach (var (box, mem) in new[] { (LeanCpus, false), (DeskCpus, false), (LeanMem, true), (DeskMem, true) })
            {
                box.Minimum = mem ? h.D("min_memory_mib") / 1024 : h.D("min_cpus");
                box.Maximum = mem ? h.D("max_memory_mib") / 1024 : h.D("max_cpus");
            }
            var lean = p.N("profiles").N("lean"); var desk = p.N("profiles").N("desktop");
            LeanCpus.Value = lean.I("cpus"); LeanMem.Value = Math.Round(lean.D("memory_mib") / 1024, 1);
            DeskCpus.Value = desk.I("cpus"); DeskMem.Value = Math.Round(desk.D("memory_mib") / 1024, 1);
            LimitsText.Text = $"This PC has {Fmt.GbMib(h.I("memory_mib"))} of memory and {h.I("cpus")} logical cores. "
                + $"Choose {h.I("min_cpus")} to {h.I("max_cpus")} cores, {Fmt.GbMib(h.I("min_memory_mib"))} to {Fmt.GbMib(h.I("max_memory_mib"))} (half of this PC's memory at most)."
                + (p.B("restart_pending") ? " The running macOS keeps its size until it restarts." : "");
        }
        finally { rendering = false; }
    }
    async void Profiles_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        var on = ProfilesSwitch.IsOn;
        ProfilesSwitch.IsEnabled = false;
        var r = await Lifecycle.Settings.Apply("/api/settings/resource-profiles", new JsonObject { ["enabled"] = on });
        if (!r.Ok) Ui.Fail(r, r.Error ?? "Couldn't change the setting.");
        else Ui.Toast(on ? "Resource profiles are on. They apply the next time macOS starts." : "Resource profiles are off. Your own sizes return the next time macOS starts.");
        ProfilesSwitch.IsEnabled = true;
        await Profiles.RefreshAsync(); await RefreshResources();
    }
    void Profile_ValueChanged(NumberBox s, NumberBoxValueChangedEventArgs e)
    {
        if (rendering || double.IsNaN(s.Value)) return;
        rendering = true;
        try
        {
            // The Mac desktop profile is never smaller than the lean one.
            if (DeskCpus.Value < LeanCpus.Value) DeskCpus.Value = LeanCpus.Value;
            if (DeskMem.Value < LeanMem.Value) DeskMem.Value = LeanMem.Value;
        }
        finally { rendering = false; }
        profileDirty = true;
        saveTimer.Stop(); saveTimer.Start();                      // save once the user stops changing
    }
    static JsonObject Size(NumberBox cpus, NumberBox gb) => new() { ["cpus"] = (int)Math.Round(cpus.Value), ["memory_mib"] = (int)Math.Round(gb.Value * 1024) };
    async Task SaveProfiles()
    {
        var r = await Lifecycle.Settings.Apply("/api/settings/resource-profiles", new JsonObject { ["lean"] = Size(LeanCpus, LeanMem), ["desktop"] = Size(DeskCpus, DeskMem) });
        profileDirty = false;
        if (r.Ok) Ui.Toast(r.Json.B("adjusted") ? "Saved, adjusted to fit this PC. The new sizes apply the next time macOS starts." : "Saved. The new sizes apply the next time macOS starts.");
        else Ui.Fail(r, r.Error ?? "Couldn't save the sizes.");
        await Profiles.RefreshAsync();
    }
}
