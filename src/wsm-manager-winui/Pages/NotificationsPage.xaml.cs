using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// GET/POST /api/settings/notifications (a POST carries only the keys that change), POST /api/notify/test.
public sealed partial class NotificationsPage : Page
{
    bool rendering;
    JsonNode? notify;

    public NotificationsPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) { Wsm.AppsChanged += AppsChanged; await Refresh(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => Wsm.AppsChanged -= AppsChanged;
    // The app list is polled every few seconds: rebuild the rules only when an app was added or removed.
    string appKey = "";
    static string AppKey() => string.Join("|", Wsm.Apps.Select(a => a.S("id")));
    async void AppsChanged() { if (!rendering && AppKey() != appKey) await Refresh(); }

    async Task Refresh()
    {
        var r = await Api.Get("/api/settings/notifications");
        if (r.Json.Bn("enabled") is not bool enabled)
        {
            NotifyCard.IsEnabled = DndCard.IsEnabled = BodyCard.IsEnabled = NotifyAppsCard.IsEnabled = false;
            if (r.Offline) NotifyBadge.SetWaiting(); else NotifyBadge.Set("Not in this version", "bad");
            NotifyBadge.Visibility = Visibility.Visible;
            ToolTipService.SetToolTip(NotifyBadge, r.Offline ? Wsm.Waiting : "This version of WSM can't show Mac notifications.");
            return;
        }
        notify = r.Json;
        rendering = true;
        try
        {
            NotifyCard.IsEnabled = true;
            NotifyBadge.Visibility = Visibility.Collapsed;
            NotifySwitch.IsOn = enabled;
            // Like PowerToys, the rows under the switch are greyed while it is off.
            DndCard.IsEnabled = BodyCard.IsEnabled = NotifyAppsCard.IsEnabled = enabled;
            NotifyDndSwitch.IsOn = notify.B("respect_focus_assist");
            NotifyBodySwitch.IsOn = notify.B("show_body");
            appKey = AppKey();
            var rules = notify.A("apps").Items().Where(x => x.S("bundle") != null).ToDictionary(x => x.S("bundle")!, x => x.S("mode") ?? "default");
            var apps = Wsm.Apps.Where(a => !SystemApps.Ids.Contains(a.S("id") ?? "")).Select(a => (Id: a.S("id") ?? "", Name: a.S("name") ?? a.S("id") ?? "")).ToList();
            var known = apps.Select(a => a.Id).ToHashSet();
            apps.AddRange(rules.Keys.Where(b => !known.Contains(b)).Select(b => (b, b)));
            NotifyAppsCard.Items.Clear();
            NotifyAppsEmpty.Visibility = apps.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
            foreach (var (id, name) in apps.OrderBy(a => a.Item2, StringComparer.CurrentCultureIgnoreCase))
            {
                var box = new ComboBox { MinWidth = 180 };
                foreach (var (mode, label) in new[] { ("default", "Show"), ("silent", "Show without sound"), ("mute", "Mute") })
                    box.Items.Add(new ComboBoxItem { Content = label, Tag = mode });
                var current = rules.GetValueOrDefault(id, "default");
                box.SelectedItem = box.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == current) ?? box.Items[0];
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, $"Notifications from {name}");
                box.SelectionChanged += async (_, _) =>
                {
                    if (rendering || box.SelectedItem is not ComboBoxItem { Tag: string mode }) return;
                    var next = new JsonArray();
                    foreach (var x in notify.A("apps").Items()) if (x.S("bundle") != id) next.Add(x.DeepClone());
                    if (mode != "default") next.Add(new JsonObject { ["bundle"] = id, ["mode"] = mode });
                    await Save(new JsonObject { ["apps"] = next });
                };
                var muted = new Badge { Text = current == "mute" ? "Muted" : "No sound", Tone = current == "mute" ? "neutral" : "busy", Glyph = current == "mute" ? "\uE7ED" : "\uE74F",
                                        Visibility = current == "default" ? Visibility.Collapsed : Visibility.Visible };
                NotifyAppsCard.Items.Add(new SettingsCard
                {
                    Header = name,
                    HeaderIcon = new ImageIcon { Source = new Microsoft.UI.Xaml.Media.Imaging.BitmapImage(new Uri(Api.IconUrl(id, 32))) { DecodePixelWidth = 32 } },
                    Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Children = { muted, box } },
                });
            }
        }
        finally { rendering = false; }
    }
    async Task Save(JsonObject patch)
    {
        // Generous timeout, retried while wsmd is busy, read back afterwards (SettingWriter).
        var r = await Lifecycle.Settings.Apply("/api/settings/notifications", patch, SettingWriter.ReadBack(p => Api.Get(p), "/api/settings/notifications", patch));
        if (!r.Ok) Ui.Fail(r, "Couldn't change the setting.");
        await Refresh();
    }
    async void Notify_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering || s is not ToggleSwitch { Tag: string key } t) return;
        await Save(new JsonObject { [key] = t.IsOn });
    }
    async void NotifyTest_Click(object s, RoutedEventArgs e)
    {
        NotifyTest.IsEnabled = false;
        var r = await Api.Post("/api/notify/test", "{}");
        if (r.Ok) Ui.Toast("Sent. Nothing appeared? Check Focus Assist.", InfoBarSeverity.Success);
        else Ui.Fail(r, r.Error ?? "Couldn't send it.");
        NotifyTest.IsEnabled = true;
    }
}
