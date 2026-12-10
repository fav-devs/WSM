using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// Mac > Settings: the Mac's WSM switches (MacSettings.cs). Every change goes to macOS and the page shows the list
// the Mac sends back, so it always shows what the Mac really has, not what was asked for.
public sealed partial class MacSettingsPage : Page
{
    bool rendering, busy;

    public MacSettingsPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await Refresh();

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
        var st = MacSettings.StatusOf(r, v, Wsm.NoService);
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
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "The Mac didn't take that change.", InfoBarSeverity.Error);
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
        ReportText.Text = r.Ok ? MacSettings.Report(r.Json.S("output")) : r.Offline ? Wsm.NoService : r.Error ?? "The Mac didn't answer.";
        ReportBox.Visibility = Visibility.Visible;
        if (r.Ok && MacSettings.Parse(r.Json) != null) Show(r);
        else await Refresh();
    }

    async void Refresh_Click(object sender, RoutedEventArgs e) => await Refresh();
    void CopyReport_Click(object sender, RoutedEventArgs e) => Ui.Copy(ReportText.Text, "Report copied.");
}
