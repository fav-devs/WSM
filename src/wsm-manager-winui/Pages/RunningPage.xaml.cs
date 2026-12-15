using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// GET /api/mac/apps every 3 s while shown; POST /api/mac/apps/{activate,hide,quit} {"bundle"} and /api/mac/apps/sync.
// GET /api/companion/log and POST /api/companion/push. What to show comes from MacApps (tested on Linux).
// The cards are rebuilt only when the answer changed, so a poll never takes the keyboard focus away.
public sealed partial class RunningPage : Page
{
    readonly DispatcherTimer poll = new() { Interval = TimeSpan.FromSeconds(3) };
    string appsKey = "", logKey = "";
    bool refreshing;

    public RunningPage()
    {
        InitializeComponent();
        poll.Tick += async (_, _) => await Refresh();
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e) { appsKey = logKey = ""; poll.Start(); await Refresh(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => poll.Stop();

    async Task Refresh()
    {
        if (refreshing) return;
        refreshing = true;
        try { await RefreshApps(); await RefreshLog(); }
        finally { refreshing = false; }
    }

    // ---------- apps ----------
    async Task RefreshApps()
    {
        var r = await Api.Get("/api/mac/apps");
        if (!r.Offline) App.Main?.SetRunningCount(MacApps.Count(r.Json));
        var key = r.Offline ? "offline" : r.Json?.ToJsonString() ?? "";
        // updated_ms changes on every report; only the apps matter.
        if (!r.Offline && r.Json.N("apps") is JsonNode apps) key = $"{r.Json.Bn("known")}|{apps.ToJsonString()}";
        if (key == appsKey) return;
        appsKey = key;

        var note = MacApps.Note(r.Json, r.Offline);
        AppsNote.Text = note;
        AppsNote.Visibility = note.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        AppsList.Children.Clear();
        if (r.Offline || !MacApps.Known(r.Json)) return;
        foreach (var a in MacApps.Shown(r.Json)) AppsList.Children.Add(AppCard(a));
        var helpers = MacApps.Helpers(r.Json);
        if (helpers.Count > 0)
            AppsList.Children.Add(new SettingsCard
            {
                Header = MacApps.Plural(helpers.Count, "background helper", "background helpers"),
                Description = string.Join(", ", helpers.Select(MacApps.Name)),
                HeaderIcon = new FontIcon { Glyph = "" },
            });
    }

    SettingsCard AppCard(JsonNode a)
    {
        string bundle = a.S("bundle") ?? "", name = MacApps.Name(a);
        var tags = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, VerticalAlignment = VerticalAlignment.Center };
        if (a.S("badge") is { Length: > 0 } badge)
        {
            var b = new Badge { Text = badge, Tone = "accent", Glyph = "" };
            ToolTipService.SetToolTip(b, "Badge on its Dock icon");
            AutomationProperties.SetName(b, $"Dock badge {badge}");
            tags.Children.Add(b);
        }
        if (a.B("active")) tags.Children.Add(new Badge { Text = "In front", Tone = "good" });
        if (a.B("hidden")) tags.Children.Add(new Badge { Text = "Hidden", Tone = "neutral", Glyph = "" });

        var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        Button Act(string label, string verb)
        {
            var btn = new Button { Content = label };
            AutomationProperties.SetName(btn, $"{label} {name}");
            btn.Click += async (_, _) => await Run(verb, bundle, name, btn);
            buttons.Children.Add(btn);
            return btn;
        }
        Act("Show", "activate");
        if (MacApps.CanHide(a)) Act("Hide", "hide");
        if (MacApps.CanQuit(a)) Act("Quit", "quit");

        var card = new SettingsCard
        {
            Header = name,
            Description = MacApps.Where(a) is { Length: > 0 } where ? where : null,
            Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Children = { tags, buttons } },
        };
        ToolTipService.SetToolTip(card, bundle);
        card.HeaderIcon = Icon(bundle, card);
        return card;
    }

    // wsmd serves icons for added apps and for the apps that ship with macOS; any other app gets a plain glyph.
    static IconElement Icon(string bundle, SettingsCard card)
    {
        IconElement Plain() => new FontIcon { Glyph = "" };
        bool known = SystemApps.Ids.Contains(bundle) || Wsm.Apps.Any(x => x.S("id") == bundle);
        if (!known) return Plain();
        var img = new BitmapImage(new Uri(Api.IconUrl(bundle, 32))) { DecodePixelWidth = 32 };
        img.ImageFailed += (_, _) => card.HeaderIcon = Plain();
        return new ImageIcon { Source = img };
    }

    async Task Run(string verb, string bundle, string name, Button button)
    {
        if (verb == "quit" && !await Ui.Confirm($"Quit {name}?", "The app may ask to save changes first, on the Mac.", "Quit", destructive: true)) return;
        button.IsEnabled = false;
        var r = await Api.Post($"/api/mac/apps/{verb}", new JsonObject { ["bundle"] = bundle });
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : MacApps.ActionError(r.Error, name), InfoBarSeverity.Error);
        await Task.Delay(600);   // macOS reports the change with its next list
        appsKey = "";
        await Refresh();
    }

    async void Sync_Click(object s, RoutedEventArgs e)
    {
        SyncButton.IsEnabled = false;
        var r = await Api.Post("/api/mac/apps/sync");
        if (r.Offline) Ui.Toast(Wsm.NoService, InfoBarSeverity.Error);
        await Task.Delay(800);
        appsKey = logKey = "";
        await Refresh();
        SyncButton.IsEnabled = true;
    }

    // ---------- WSM Companion ----------
    async Task RefreshLog()
    {
        var r = await Api.Get("/api/companion/log");
        var why = MacApps.LogUnavailable(r.Json, r.Offline);
        PushButton.IsEnabled = why == null;
        var rows = why == null ? MacApps.Log(r.Json) : new();
        var key = why ?? string.Join("\n", rows.Select(x => $"{x.When}|{x.What}|{x.Outcome}"));
        if (key == logKey) return;
        logKey = key;
        LogCard.Items.Clear();
        LogEmpty.Text = why ?? "Nothing yet.";
        LogEmpty.Visibility = rows.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        foreach (var (when, what, outcome, ok) in rows)
            LogCard.Items.Add(new SettingsCard
            {
                Header = what,
                Description = when.Length > 0 ? when : null,
                Content = new Badge { Text = outcome, Tone = ok ? "good" : "bad" },
            });
    }

    async void Push_Click(object s, RoutedEventArgs e)
    {
        PushButton.IsEnabled = false;
        var r = await Api.Post("/api/companion/push");
        if (r.Ok) Ui.Toast("Sent to the Mac.", InfoBarSeverity.Success);
        else Ui.Toast(r.Offline ? Wsm.NoService : "macOS isn't running.", InfoBarSeverity.Error);
        PushButton.IsEnabled = true;
    }
}
