using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// A section of the Files & Network page (Pages/FilesNetworkPage.xaml.cs).
// GET/POST /api/settings/links: mac_to_windows, default ("windows" or "mac"), rules [{ match, target }].
public sealed partial class LinksSection : UserControl, ISection
{
    bool rendering;
    JsonNode? links;

    public LinksSection() => InitializeComponent();
    public async void Shown() => await Refresh();
    public void Hidden() { }

    async Task Refresh()
    {
        var r = await Api.Get("/api/settings/links");
        if (r.Json.A("rules") is not JsonArray rules)
        {
            LinksCard.IsEnabled = DefaultCard.IsEnabled = LinkRulesCard.IsEnabled = false;
            if (r.Offline) LinksBadge.SetWaiting(); else LinksBadge.Set("Not in this version", "bad");
            LinksBadge.Visibility = Visibility.Visible;
            ToolTipService.SetToolTip(LinksBadge, r.Offline ? Wsm.Waiting : "This version of WSM can't route links.");
            return;
        }
        links = r.Json;
        rendering = true;
        try
        {
            LinksCard.IsEnabled = DefaultCard.IsEnabled = LinkRulesCard.IsEnabled = true;
            LinksBadge.Visibility = Visibility.Collapsed;
            LinksSwitch.IsOn = links.B("mac_to_windows");
            var def = links.S("default") ?? "windows";
            LinksDefault.SelectedItem = LinksDefault.Items.OfType<ComboBoxItem>().FirstOrDefault(i => (string)i.Tag == def);
            LinkRulesCard.Items.Clear();
            if (rules.Count == 0) LinkRulesCard.Items.Add(new SettingsCard { Header = "No rules yet" });
            int i = 0;
            foreach (var rule in rules.Items())
            {
                int index = i++;
                var match = rule.S("match") ?? "";
                var remove = new Button { Content = "Remove" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(remove, $"Remove the rule for {match}");
                remove.Click += async (_, _) =>
                {
                    var next = new JsonArray();
                    int j = 0;
                    foreach (var x in links.A("rules").Items()) if (j++ != index) next.Add(x.DeepClone());
                    await Save(new JsonObject { ["rules"] = next });
                };
                bool toMac = rule.S("target") == "mac";
                var where = new Badge { Text = toMac ? "macOS" : "Windows", Tone = toMac ? "accent" : "neutral", Glyph = toMac ? "\uE7F8" : "\uE977" };
                ToolTipService.SetToolTip(where, $"Opens in {where.Text}");
                LinkRulesCard.Items.Add(new SettingsCard
                {
                    Header = match, HeaderIcon = new FontIcon { Glyph = "\uE774" },
                    Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 12, Children = { where, remove } },
                });
            }
        }
        finally { rendering = false; }
    }
    async Task<bool> Save(JsonObject patch)
    {
        var r = await Lifecycle.Settings.Apply("/api/settings/links", patch, SettingWriter.ReadBack(p => Api.Get(p), "/api/settings/links", patch));
        if (!r.Ok) Ui.Fail(r, r.Error ?? "Couldn't change the setting.");
        await Refresh();
        return r.Ok;
    }
    async void Links_Toggled(object s, RoutedEventArgs e) { if (!rendering) await Save(new JsonObject { ["mac_to_windows"] = LinksSwitch.IsOn }); }
    async void LinksDefault_Changed(object s, SelectionChangedEventArgs e)
    {
        if (!rendering && LinksDefault.SelectedItem is ComboBoxItem { Tag: string v }) await Save(new JsonObject { ["default"] = v });
    }
    void LinkHost_KeyDown(object s, Microsoft.UI.Xaml.Input.KeyRoutedEventArgs e)
    {
        if (e.Key == Windows.System.VirtualKey.Enter) { e.Handled = true; LinkAdd_Click(s, e); }
    }
    void Msg(string t) { LinkMsg.Text = t; LinkMsg.Visibility = t.Length > 0 ? Visibility.Visible : Visibility.Collapsed; }
    async void LinkAdd_Click(object s, RoutedEventArgs e)
    {
        var host = Regex.Replace(LinkHost.Text.Trim().ToLowerInvariant(), "^https?://", "");
        host = Regex.Replace(host, "/.*$", "");
        if (!Regex.IsMatch(host, "^[a-z0-9.*=-]+$") || !host.Contains('.')) { Msg("Enter a site like github.com."); return; }
        if (links == null) { Msg(Wsm.Waiting); return; }
        var target = (LinkTarget.SelectedItem as ComboBoxItem)?.Tag as string ?? "mac";
        var next = new JsonArray();
        foreach (var x in links.A("rules").Items()) if (x.S("match") != host) next.Add(x.DeepClone());
        next.Add(new JsonObject { ["match"] = host, ["target"] = target });
        LinkHost.Text = "";
        Msg("");
        if (!await Save(new JsonObject { ["rules"] = next })) Msg("Couldn't save.");
    }
}
