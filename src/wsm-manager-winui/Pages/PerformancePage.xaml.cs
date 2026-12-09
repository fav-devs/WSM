using System.Text.Json.Nodes;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
using Windows.Foundation;
namespace WsmManager.Pages;

public sealed partial class PerformancePage : Page
{
    static readonly int[] MemChoices = { 4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536 };
    static readonly int[] CpuChoices = { 2, 4, 6, 8, 10, 12, 14, 16 };
    JsonNode? resources;
    bool rendering, profileDirty;
    readonly DispatcherTimer saveTimer = new() { Interval = TimeSpan.FromMilliseconds(700) };

    public PerformancePage()
    {
        InitializeComponent();
        saveTimer.Tick += async (_, _) => { saveTimer.Stop(); await SaveProfiles(); };
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        Wsm.Changed += Render; Wsm.AppsChanged += Render; Profiles.Changed += RenderProfiles; Desk.Changed += Render;
        Render(); RenderProfiles();
        await RefreshResources(); await RefreshIdle();
    }
    protected override async void OnNavigatedFrom(NavigationEventArgs e)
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
        MemSub.Text = ram > 0 ? (used > 0 ? $"of {Fmt.Gb(ram)} allocated ({Math.Round(used / ram * 100)}%)" : $"Up to {Fmt.Gb(ram)} while apps are open") : "";
        DrawSpark();
        UptimeText.Text = vm.D("uptime_ms") > 0 && Wsm.Runtime != "stopped" ? Fmt.Uptime(vm.D("uptime_ms")) : "–";
        StateText.Text = Wsm.StateLabel;
        CpusText.Text = vm.I("vcpus") > 0 ? vm.I("vcpus").ToString() : "–";
        GpuText.Text = vm.S("compositor_gpu") is { Length: > 0 } g ? $"GPU: {g}" : "";
        OpenText.Text = Wsm.Runtime == "ready" ? Wsm.Running.Count.ToString() : "–";
        ModeText.Text = Desk.Active ? "Mac desktop" : "App windows";
        if (host.D("total_ram_mb") is var total && total > 0)
        {
            var usedH = total - host.D("avail_ram_mb");
            var pct = Math.Round(usedH / total * 100);
            HostText.Text = Fmt.Gb(usedH);
            HostSub.Text = $"of {Fmt.Gb(total)} in use ({pct}%)" + (host.S("cpu_name") is { Length: > 0 } cpu ? $". {cpu}" : "");
            HostMeter.Value = pct;
        }
        else { HostText.Text = "–"; HostSub.Text = ""; HostMeter.Value = 0; }
    }
    void Spark_SizeChanged(object s, SizeChangedEventArgs e) => DrawSpark();
    void DrawSpark()
    {
        var pts = new Microsoft.UI.Xaml.Media.PointCollection();
        double w = SparkHost.ActualWidth, h = SparkHost.ActualHeight, max = Math.Max(Wsm.Vm.D("ram_mb"), 1);
        var hist = Wsm.MemHistory;
        if (w > 0 && hist.Count > 1)
            for (int i = 0; i < hist.Count; ++i)
                pts.Add(new Point(w * i / (Wsm.MaxSamples - 1) + w * (Wsm.MaxSamples - hist.Count) / (Wsm.MaxSamples - 1), h - 1 - (h - 2) * Math.Min(1, hist[i] / max)));
        Spark.Points = pts;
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
            ResourcesCard.Description = $"This PC has {Math.Round(r.D("host_mib") / 1024)} GB and {r.I("host_cpus")} cores.";
        }
        finally { rendering = false; }
        RenderProfiles();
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
        var r = await Api.Post("/api/settings/resources", $"{Chosen(CpuBox)} {Chosen(MemBox)}");
        await RefreshResources();
        if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't change the runtime's resources.", InfoBarSeverity.Error); return; }
        if (r.Json.B("restart_needed"))
        {
            if (await Ui.Confirm("Restart macOS now?", "The new memory and cores are used after a restart. Open Mac apps will close.", "Restart"))
                await Wsm.RestartAsync("macOS is restarting with the new resources.");
            else Ui.Toast("Saved. The new resources apply the next time macOS starts.");
        }
        else Ui.Toast("Saved.", InfoBarSeverity.Success);
    }

    // ---------- sleep when idle ----------
    async Task RefreshIdle()
    {
        var r = await Api.Get("/api/settings/idle-shutdown");
        if (r.Offline) return;
        rendering = true; IdleSwitch.IsOn = r.Json.B("enabled"); rendering = false;
        if (r.Json.D("host_mib") is var h && h > 0 && h <= 8192 && !r.Json.B("enabled"))
            IdleCard.Description = "Recommended on this PC. Shut macOS down after the last app closes.";
    }
    async void Idle_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        IdleSwitch.IsEnabled = false;
        var r = await Api.Post("/api/settings/idle-shutdown", IdleSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        IdleSwitch.IsEnabled = true;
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
            LimitsText.Text = $"This PC has {Fmt.GbMib(h.I("memory_mib"))} of memory and {h.I("cpus")} logical cores. Choose {h.I("min_cpus")} to {h.I("max_cpus")} cores and "
                + $"{Fmt.GbMib(h.I("min_memory_mib"))} to {Fmt.GbMib(h.I("max_memory_mib"))} (half of this PC's memory at most)."
                + (p.B("restart_pending") ? " The running macOS keeps its size until it restarts." : "");
        }
        finally { rendering = false; }
    }
    async void Profiles_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        var on = ProfilesSwitch.IsOn;
        ProfilesSwitch.IsEnabled = false;
        var r = await Api.Post("/api/settings/resource-profiles", new JsonObject { ["enabled"] = on });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't change the setting.", InfoBarSeverity.Error);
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
        var r = await Api.Post("/api/settings/resource-profiles", new JsonObject { ["lean"] = Size(LeanCpus, LeanMem), ["desktop"] = Size(DeskCpus, DeskMem) });
        profileDirty = false;
        if (r.Ok) Ui.Toast(r.Json.B("adjusted") ? "Saved, adjusted to fit this PC. The new sizes apply the next time macOS starts." : "Saved. The new sizes apply the next time macOS starts.");
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't save the sizes.", InfoBarSeverity.Error);
        await Profiles.RefreshAsync();
    }
}
