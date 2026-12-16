using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// Now the Mac section of the Settings page (was the Mac settings page).
// Mac > Settings: the Mac's WSM switches (MacSettings.cs). Every change goes to macOS and the page shows the list
// the Mac sends back, so it always shows what the Mac really has, not what was asked for.
public sealed partial class MacSettingsSection : UserControl, ISection
{
    bool rendering, busy;
    // SIP (Sip in MacSettings.cs): what wsmd has; sipQuiet while the switch is set from code, sipBusy while asking or saving.
    Sip.State? sip;
    bool sipQuiet, sipBusy;
    static bool sipAsked;   // the first-time question, once per Manager session
    // Visual effects (Glass in MacSettings.cs): the same, with its own flags and SettingWriter key, so a change to one
    // switch in flight never holds up or replaces the other.
    Glass.State? glass;
    bool glassQuiet, glassBusy;

    public MacSettingsSection() => InitializeComponent();
    public async void Shown()
    {
        var macosLoad = RefreshMacos(firstLook: true);
        await Refresh();
        await macosLoad;
    }
    public void Hidden() { }

    async Task Refresh()
    {
        if (busy) return;
        busy = true;
        RefreshButton.IsEnabled = false;
        try
        {
            StatusBadge.Set("Checking", "busy", "");
            var r = await Api.Get(MacSettings.Path, 40_000);
            Show(r);
        }
        finally { busy = false; RefreshButton.IsEnabled = true; }
    }

    void Show(ApiResult r)
    {
        var v = MacSettings.Parse(r.Json);
        var st = MacSettings.StatusOf(r, v, Wsm.Waiting);
        StatusBadge.Set(st.Badge, st.Tone);
        StatusNote.Text = st.Note;
        StatusNote.Visibility = st.Note.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        if (v == null)
        {
            SwitchSection.Visibility = ActionSection.Visibility = Visibility.Collapsed;
            return;
        }
        rendering = true;
        try
        {
            SwitchList.Children.Clear();
            foreach (var s in v.Settings) SwitchList.Children.Add(Row(s));
            SwitchSection.Visibility = v.Settings.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
            ActionList.Children.Clear();
            foreach (var a in v.Actions)
            {
                var b = new Button { Content = "Run", Tag = a };
                AutomationProperties.SetName(b, a.Title);
                b.Click += Action_Click;
                ActionList.Children.Add(new SettingsCard { Header = a.Title, Description = a.Detail, Content = b, HeaderIcon = new FontIcon { Glyph = MacSettings.Glyph(a.Id) } });
            }
            ActionSection.Visibility = v.Actions.Count > 0 ? Visibility.Visible : Visibility.Collapsed;
        }
        finally { rendering = false; }
    }

    SettingsCard Row(MacSettings.Setting s)
    {
        FrameworkElement control;
        if (!s.Available) control = new Badge { Text = "Not on this Mac", Tone = "neutral" };
        else if (s.IsChoice)
        {
            var box = new ComboBox { Tag = s, MinWidth = 200 };
            foreach (var c in s.Choices) box.Items.Add(new ComboBoxItem { Content = MacSettings.ChoiceTitle(s.Id, c), Tag = c });
            box.SelectedIndex = s.Choices.ToList().IndexOf(s.Value);
            box.SelectionChanged += Choice_Changed;
            AutomationProperties.SetName(box, s.Title);
            control = box;
        }
        else
        {
            var sw = new ToggleSwitch { IsOn = s.On, Tag = s, OnContent = "On", OffContent = "Off" };
            sw.Toggled += Switch_Toggled;
            AutomationProperties.SetName(sw, s.Title);
            control = sw;
        }
        return new SettingsCard
        {
            Header = s.Title, Description = s.Detail, Content = control, IsEnabled = s.Available,
            HeaderIcon = new FontIcon { Glyph = MacSettings.Glyph(s.Id) },
        };
    }

    async void Switch_Toggled(object sender, RoutedEventArgs e)
    {
        if (rendering || sender is not ToggleSwitch { Tag: MacSettings.Setting s } t) return;
        await Change(s, t.IsOn ? "on" : "off", t);
    }

    async void Choice_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (rendering || sender is not ComboBox { Tag: MacSettings.Setting s } box || box.SelectedItem is not ComboBoxItem { Tag: string value }) return;
        if (value == s.Value) return;
        await Change(s, value, box);
    }

    async Task Change(MacSettings.Setting s, string value, Control control)
    {
        if (MacSettings.Confirm(s.Id, value) is { } q && !await Ui.Confirm(q.Title, q.Text, q.Ok, destructive: true))
        {
            await Refresh();   // puts the switch back
            return;
        }
        control.IsEnabled = false;
        busy = true;
        StatusBadge.Set("Changing", "busy", "");
        ApiResult r;
        try { r = await Api.Post(MacSettings.Path, MacSettings.Change(s.Id, value), MacSettings.ChangeTimeoutMs); }
        finally { busy = false; }
        if (r.Ok) Ui.Toast(MacSettings.Done(s, value), InfoBarSeverity.Success);
        else Ui.Fail(r, r.Error ?? "The Mac didn't take that change.");
        if (r.Ok && MacSettings.Parse(r.Json) != null) Show(r);   // the fresh list came with the answer
        else await Refresh();
    }

    async void Action_Click(object sender, RoutedEventArgs e)
    {
        if (busy || sender is not Button { Tag: MacSettings.Action a } b) return;
        b.IsEnabled = false;
        busy = true;
        StatusBadge.Set("Working", "busy", "");
        ApiResult r;
        try { r = await Api.Post(MacSettings.Path, MacSettings.Run(a.Id), MacSettings.ChangeTimeoutMs); }
        finally { busy = false; }
        ReportTitle.Text = r.Ok ? a.Title : $"{a.Title}: something is wrong";
        ReportText.Text = r.Ok ? MacSettings.Report(r.Json.S("output")) : r.Offline ? Wsm.Waiting : r.Error ?? "The Mac didn't answer.";
        ReportBox.Visibility = Visibility.Visible;
        if (r.Ok && MacSettings.Parse(r.Json) != null) Show(r);
        else await Refresh();
    }

    async void Refresh_Click(object sender, RoutedEventArgs e) => await Task.WhenAll(Refresh(), RefreshMacos());
    void CopyReport_Click(object sender, RoutedEventArgs e) => Ui.Copy(ReportText.Text, "Report copied.");

    // ---------- GET /api/settings/macos: SIP and visual effects ----------
    async Task RefreshMacos(bool firstLook = false)
    {
        var r = await Api.Get(Sip.Path);
        var s = Sip.Parse(r.Json);
        ShowSip(s, s == null ? Sip.Unavailable(r, Wsm.Waiting) : "");
        var g = Glass.Parse(r.Json);
        ShowGlass(g, g == null ? Glass.Unavailable(r, Wsm.Waiting) : "");
        // Not chosen yet: ask once per session (not while --screenshot draws the page unattended).
        if (firstLook && s is { Acknowledged: false } && !sipAsked && App.Options.Screenshot == null)
        {
            sipAsked = true;
            await DecideSip();
        }
    }

    void ShowSip(Sip.State? s, string why)
    {
        sip = s;
        var line = s != null ? Sip.Line(s) : why;
        SipStatus.Text = line;
        SipStatus.Visibility = line.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        SipSwitch.IsEnabled = s != null && !sipBusy;
        if (s != null) SetSipSwitch(s.On);
        if (s is { RestartNeeded: false }) SipRestartNotice.IsOpen = false;
    }

    // Toggled fires when IsOn is set from code too: sipQuiet keeps that from counting as the user's change.
    void SetSipSwitch(bool on)
    {
        sipQuiet = true;
        try { SipSwitch.IsOn = on; }
        finally { sipQuiet = false; }
    }

    async void Sip_Toggled(object sender, RoutedEventArgs e)
    {
        if (sipQuiet || sip == null) return;
        var want = SipSwitch.IsOn;
        SetSipSwitch(sip.On);   // stays as wsmd has it until the user confirms in the dialog
        if (sipBusy || want == sip.On) return;
        await DecideSip();
    }

    // Shows the pros and cons and saves what the user picks. Escape saves nothing: an unchosen setting is asked again.
    async Task DecideSip()
    {
        if (sipBusy || sip == null) return;
        sipBusy = true;
        SipSwitch.IsEnabled = false;
        try
        {
            var choice = await AskSip();
            if (choice == null || sip == null || (sip.Acknowledged && choice == sip.Value)) return;   // nothing to change
            var r = await Lifecycle.Settings.Apply(Sip.Path, Sip.Change(choice), SettingWriter.ReadBack(p => Api.Get(p), Sip.Path, Sip.Change(choice)));
            var s = r.Ok ? Sip.Parse(r.Json) : null;
            if (r.Ok)
            {
                Ui.Toast($"System Integrity Protection in macOS: {choice}.", InfoBarSeverity.Success);
                if (s?.RestartNeeded == true) SipRestartNotice.IsOpen = true;
            }
            else Ui.Fail(r, "Couldn't change System Integrity Protection.");
            if (s != null)
            {
                ShowSip(s, "");
                if (Glass.Parse(r.Json) is { } g) ShowGlass(g, "");   // the answer is the whole object
            }
            else await RefreshMacos();
        }
        finally
        {
            sipBusy = false;
            SipSwitch.IsEnabled = sip != null;
        }
    }

    // "off" (Turn off SIP), "on" (Keep SIP on), or null when closed with Escape.
    static async Task<string?> AskSip()
    {
        var d = new ContentDialog
        {
            Title = Sip.DialogTitle,
            Content = Explainer(Sip.Explainer),
            PrimaryButtonText = "Turn off SIP",
            CloseButtonText = "Keep SIP on",
            DefaultButton = ContentDialogButton.Close,   // the safe choice
        };
        // Close and Escape both end with ContentDialogResult.None: only the button counts as a choice.
        var kept = false;
        d.CloseButtonClick += (_, _) => kept = true;
        var result = await Ui.ShowDialog(d);
        return result == ContentDialogResult.Primary ? "off" : kept ? "on" : null;
    }

    // ---------- Visual effects in macOS (Liquid Glass and transparency) ----------
    void ShowGlass(Glass.State? g, string why)
    {
        glass = g;
        var line = g != null ? Glass.Line(g) : why;
        GlassStatus.Text = line;
        GlassStatus.Visibility = line.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        GlassSwitch.IsEnabled = g != null && !glassBusy;
        if (g != null && !glassBusy) SetGlassSwitch(g.On);   // while asking, the switch shows the user's pick
    }

    void SetGlassSwitch(bool on)
    {
        glassQuiet = true;
        try { GlassSwitch.IsOn = on; }
        finally { glassQuiet = false; }
    }

    // The switch stays where the user put it while the dialog asks; Cancel (or a failed change) puts it back.
    async void Glass_Toggled(object sender, RoutedEventArgs e)
    {
        if (glassQuiet || glass == null) return;
        var on = GlassSwitch.IsOn;
        if (glassBusy || on == glass.On) return;
        glassBusy = true;
        GlassSwitch.IsEnabled = false;
        try
        {
            if (!await AskGlass(on)) return;
            var value = on ? "full" : "reduced";
            var r = await Lifecycle.Settings.Apply(Glass.Path, Glass.Change(value), Glass.ReadBack(p => Api.Get(p), value), Glass.Key);
            var g = r.Ok ? Glass.Parse(r.Json) : null;
            if (r.Ok) Ui.Toast(Glass.Done(value), InfoBarSeverity.Success);
            else Ui.Fail(r, "Couldn't change the visual effects.");
            if (g != null)
            {
                glass = g;
                if (Sip.Parse(r.Json) is { } s) ShowSip(s, "");   // the answer is the whole object
            }
            else await RefreshMacos();
        }
        finally
        {
            glassBusy = false;
            ShowGlass(glass, GlassStatus.Text);
        }
    }

    // true when the user confirms the change.
    static async Task<bool> AskGlass(bool on)
    {
        var d = new ContentDialog
        {
            Title = Glass.DialogTitle,
            Content = Explainer(Glass.Explainer),
            PrimaryButtonText = Glass.Ok(on),
            CloseButtonText = "Cancel",
            DefaultButton = ContentDialogButton.Primary,
        };
        return await Ui.ShowDialog(d) == ContentDialogResult.Primary;
    }

    // A dialog's pros and cons: each block is a paragraph, or a heading followed by its bullets.
    static ScrollViewer Explainer(string[][] blocks)
    {
        var panel = new StackPanel { Spacing = 12 };
        foreach (var block in blocks)
        {
            var group = new StackPanel { Spacing = 4 };
            for (var i = 0; i < block.Length; i++)
            {
                var t = new TextBlock { Text = block[i], TextWrapping = TextWrapping.Wrap };
                if (i == 0 && block.Length > 1) t.Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"];
                else if (i > 0) t.Margin = new Thickness(8, 0, 0, 0);
                group.Children.Add(t);
            }
            panel.Children.Add(group);
        }
        return new ScrollViewer { Content = panel, MaxHeight = 480 };
    }
}
