using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Navigation;
using Windows.Foundation;
namespace WsmManager.Pages;

// Mac > Memory: adaptive memory (Memory.cs). The settings come from wsmd (memory.json); the live numbers come with
// /api/vm/status every 2.5 s and feed the 10-minute chart. Advanced settings live in macOS (wsmg settings).
public sealed partial class MemoryPage : Page
{
    Memory.Settings? settings;
    Memory.Live live = Memory.Live.None;
    bool offline, rendering, busy;
    readonly DispatcherTimer limitTimer = new() { Interval = TimeSpan.FromMilliseconds(700) };

    public MemoryPage()
    {
        InitializeComponent();
        limitTimer.Tick += async (_, _) => { limitTimer.Stop(); await SaveLimit(); };
    }

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        Wsm.Changed += OnVm;
        OnVm();
        await RefreshSettings();
        await LoadAdvanced();
    }
    protected override async void OnNavigatedFrom(NavigationEventArgs e)
    {
        Wsm.Changed -= OnVm;
        if (limitTimer.IsEnabled) { limitTimer.Stop(); await SaveLimit(); }   // a change made just before leaving
    }

    static double Now => Environment.TickCount64 / 1000.0;

    void OnVm()
    {
        if (Wsm.Vm.N("adaptive_memory") is { } am) live = Memory.ParseLive(am);
        Memory.Recent.Add(Now, live);
        RenderLive();
        RenderStatus();
        DrawChart();
    }

    async Task RefreshSettings()
    {
        var r = await Api.Get(Memory.Path);
        offline = r.Offline;
        settings = Memory.ParseSettings(r.Json);
        if (Wsm.Vm.N("adaptive_memory") == null && r.Json.N("state") is { } st) live = Memory.ParseLive(st);
        RenderSettings();
        RenderStatus();
    }

    void RenderStatus()
    {
        var st = Memory.StatusOf(settings, live, Wsm.Runtime, offline, Wsm.NoService);
        StatusBadge.Set(st.Badge, st.Tone);
        StatusLine.Text = st.Line;
        if (st.Badge == "Waiting for restart") RestartNotice.IsOpen = true;
    }

    void RenderLive()
    {
        UsedText.Text = live.Reported ? Memory.Gb(live.UsedMib) : "–";
        AllowanceText.Text = live.Reported ? Memory.Gb(live.AllowanceMib) : "–";
        GivenText.Text = live.Reported ? Memory.Gb(live.BalloonMib) : "–";
        QemuText.Text = live.QemuWsMib > 0 ? Memory.Gb(live.QemuWsMib) : Wsm.Vm.D("working_set_mb") is > 0 and var ws ? Fmt.Gb(ws) : "–";
    }

    void RenderSettings()
    {
        rendering = true;
        try
        {
            var have = settings != null;
            AdaptiveCard.IsEnabled = LimitCard.IsEnabled = ReleaseCard.IsEnabled = have;
            if (settings == null) return;
            AdaptiveSwitch.IsOn = settings.Adaptive;
            LimitCard.IsEnabled = ReleaseCard.IsEnabled = settings.Adaptive;
            var ram = Wsm.Vm.I("ram_mb") is > 0 and var r ? r : live.TotalMib;
            var max = Memory.SliderMax(ram > 0 ? ram : 16384);
            LimitSlider.Maximum = max;
            LimitSlider.Value = Memory.LimitToSlider(settings.LimitMib, max);
            LimitText.Text = Memory.LimitText(settings.LimitMib);
            ReleaseBox.Items.Clear();
            foreach (var c in Memory.ReleaseChoices(settings.Release))
                ReleaseBox.Items.Add(new ComboBoxItem { Content = Memory.ReleaseTitle(c), Tag = c });
            ReleaseBox.SelectedIndex = Memory.ReleaseChoices(settings.Release).ToList().IndexOf(settings.Release);
        }
        finally { rendering = false; }
    }

    // ---------- the chart ----------
    void Chart_SizeChanged(object s, SizeChangedEventArgs e) => DrawChart();
    void DrawChart()
    {
        double w = ChartHost.ActualWidth, h = ChartHost.ActualHeight, now = Now;
        var top = Math.Max(Memory.Recent.Max, live.TotalMib);
        PointCollection Pts(Func<Memory.Sample, int> f)
        {
            var pc = new PointCollection();
            foreach (var (x, y) in Memory.Recent.Line(f, w, h, now, top)) pc.Add(new Point(x, y));
            return pc;
        }
        UsedLine.Points = Pts(s => s.Used);
        AllowanceLine.Points = Pts(s => s.Allowance);
        QemuLine.Points = Pts(s => s.QemuWs);
        ChartEmpty.Visibility = Memory.Recent.Samples.Count > 1 ? Visibility.Collapsed : Visibility.Visible;
        ChartTop.Text = top > 0 ? $"top: {Memory.Gb(top)}" : "";
    }

    // ---------- changes ----------
    async Task Post(System.Text.Json.Nodes.JsonObject body, string done)
    {
        busy = true;
        ApiResult r;
        try { r = await Api.Post(Memory.Path, body); }
        finally { busy = false; }
        if (r.Ok)
        {
            Ui.Toast(done, InfoBarSeverity.Success);
            if (Memory.NeedsRestart(r.Json)) RestartNotice.IsOpen = true;
        }
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "WSM didn't take that change.", InfoBarSeverity.Error);
        await RefreshSettings();
    }

    async void Adaptive_Toggled(object sender, RoutedEventArgs e)
    {
        if (rendering || busy || settings == null) return;
        var on = AdaptiveSwitch.IsOn;
        if (!on && !await Ui.Confirm("Turn off adaptive memory?",
                "macOS takes all of its memory back at once, and Windows keeps less free memory while macOS runs.", "Turn off"))
        {
            RenderSettings();
            return;
        }
        await Post(Memory.Adaptive(on), on ? "Adaptive memory is on." : "Adaptive memory is off.");
    }

    void Limit_Changed(object sender, Microsoft.UI.Xaml.Controls.Primitives.RangeBaseValueChangedEventArgs e)
    {
        if (rendering || settings == null) return;
        LimitText.Text = Memory.LimitText(Memory.SliderToLimit(e.NewValue, (int)LimitSlider.Maximum));
        limitTimer.Stop(); limitTimer.Start();   // save once the user lets go
    }
    async Task SaveLimit()
    {
        if (settings == null) return;
        var limit = Memory.SliderToLimit(LimitSlider.Value, (int)LimitSlider.Maximum);
        if (limit == settings.LimitMib) return;
        await Post(Memory.Limit(limit), $"{Memory.LimitText(limit)}.");
    }

    async void Release_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (rendering || busy || settings == null || ReleaseBox.SelectedItem is not ComboBoxItem { Tag: string r } || r == settings.Release) return;
        await Post(Memory.Release(r), $"Give memory back: {Memory.ReleaseTitle(r)}.");
    }

    async void Restart_Click(object sender, RoutedEventArgs e)
    {
        RestartNotice.IsOpen = false;
        if (!await Ui.Confirm("Restart macOS?", "Open Mac apps close. macOS starts again with the new memory setting.", "Restart")) return;
        await Wsm.RestartAsync("macOS is restarting.");
    }

    async void Check_Click(object sender, RoutedEventArgs e)
    {
        CheckButton.IsEnabled = false;
        try
        {
            var r = await Api.Get(Memory.Path);
            var c = r.Offline ? new Memory.Check("No connection", "bad", Wsm.NoService) : Memory.CheckOf(r.Json.N("state"));
            CheckBadge.Set(c.Title, c.Tone);
            CheckText.Text = c.Text;
            CheckBox.Visibility = Visibility.Visible;
        }
        finally { CheckButton.IsEnabled = true; }
    }

    // ---------- advanced: set in macOS ----------
    async Task LoadAdvanced()
    {
        var r = await Api.Get(MacSettings.Path, 40_000);
        var v = MacSettings.Parse(r.Json);
        var found = 0;
        rendering = true;
        try
        {
            foreach (var box in new[] { HeadroomBox, ShrinkBox })
            {
                box.Items.Clear();
                var s = v?.Settings.FirstOrDefault(x => x.Id == (string)box.Tag);
                box.IsEnabled = s is { Available: true, IsChoice: true };
                if (s == null) continue;
                found++;
                foreach (var c in s.Choices) box.Items.Add(new ComboBoxItem { Content = Memory.AdvancedTitle(s.Id, c), Tag = c });
                box.SelectedIndex = s.Choices.ToList().IndexOf(s.Value);
            }
        }
        finally { rendering = false; }
        AdvancedNote.Text = found == Memory.AdvancedIds.Length ? "Set in macOS; they apply within a second."
            : MacSettings.StatusOf(r, v, Wsm.NoService).Note is { Length: > 0 } n ? n
            : "macOS's WSM tools are older than these settings. They update by themselves when macOS starts.";
    }

    async void Advanced_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (rendering || sender is not ComboBox { Tag: string id } box || box.SelectedItem is not ComboBoxItem { Tag: string value }) return;
        box.IsEnabled = false;
        var r = await Api.Post(MacSettings.Path, MacSettings.Change(id, value), MacSettings.ChangeTimeoutMs);
        if (r.Ok) Ui.Toast($"{(id == "memory-headroom" ? "Room to spare" : "Giving back speed")}: {Memory.AdvancedTitle(id, value)}.", InfoBarSeverity.Success);
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "macOS didn't take that change.", InfoBarSeverity.Error);
        await LoadAdvanced();
    }
}
