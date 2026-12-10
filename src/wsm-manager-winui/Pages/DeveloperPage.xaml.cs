using System.Text.Json.Nodes;
using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// GET /api/dev/status {mac:"running"|"off", refreshing, checked_ms_ago, report:{xcode,clt,simulators,identities}}.
// With macOS off the last report stays visible and the badge says how old it is.
public sealed partial class DeveloperPage : Page
{
    readonly DispatcherTimer poll = new() { Interval = TimeSpan.FromSeconds(2) };

    public DeveloperPage()
    {
        InitializeComponent();
        poll.Tick += async (_, _) => await Refresh();
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e) { await Refresh(); await RefreshAgents(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => poll.Stop();

    async Task Refresh()
    {
        poll.Stop();
        var r = await Api.Get("/api/dev/status");
        var j = r.Json;
        if (r.Offline || j.S("mac") is not { } mac)
        {
            DevBadge.Set(r.Offline ? "No connection" : "Not in this version", r.Offline ? "bad" : "neutral");
            CheckButton.IsEnabled = false;
            return;
        }
        bool off = mac != "running", busy = j.B("refreshing");
        var rep = j.N("report") as JsonObject;
        var ago = MacTools.Ago(j.D("checked_ms_ago", -1));
        CheckButton.IsEnabled = !off && !busy;
        CheckText.Text = busy ? "Checking" : "Check now";
        if (busy) DevBadge.Set("Checking", "busy", "\uE895");
        else if (off) DevBadge.Set(rep != null ? $"Mac is off · checked {ago}" : "Mac is off", "neutral", "\uE708");
        else if (rep != null) DevBadge.Set($"Checked {ago}", "good");
        else DevBadge.Set("Waiting for the first check", "busy", "\uE895");
        ToolTipService.SetToolTip(CheckButton, off ? "Start macOS first. WSM doesn't start it for this." : null);
        Render(rep, off);
        if (busy || (!off && rep == null)) poll.Start();
    }

    void Render(JsonObject? rep, bool off)
    {
        SimsCard.Items.Clear(); IdsCard.Items.Clear();
        if (rep == null)
        {
            foreach (var b in new[] { XcodeBadge, CltBadge, SimsBadge, IdsBadge }) b.Set(off ? "Mac is off" : "–", "neutral");
            return;
        }
        var x = rep.N("xcode");
        if (x.B("installed"))
        {
            var build = x.S("build") is { Length: > 0 } bd ? $" ({bd})" : "";
            XcodeBadge.Set($"{x.S("version")}{build}", "good");
            ToolTipService.SetToolTip(XcodeCard, x.S("path"));
        }
        else { XcodeBadge.Set("Not installed", "neutral"); ToolTipService.SetToolTip(XcodeCard, null); }
        var clt = rep.N("clt");
        CltBadge.Set(clt.B("installed") ? clt.S("version") is { Length: > 0 } v ? v : "Installed" : "Not installed", clt.B("installed") ? "good" : "neutral");

        var sims = rep.A("simulators").Items().ToList();
        int booted = sims.Count(s => s.S("state") == "Booted");
        SimsBadge.Set(sims.Count == 0 ? x.B("installed") ? "None" : "Needs Xcode" : booted > 0 ? $"{sims.Count} · {booted} running" : $"{sims.Count}",
            sims.Count == 0 ? "neutral" : booted > 0 ? "good" : "accent", sims.Count == 0 ? "" : "\uE8EA");
        foreach (var s in sims.OrderByDescending(s => s.S("state") == "Booted").Take(40))
        {
            var row = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
            if (s.S("state") == "Booted") row.Children.Add(new Badge { Text = "Running", Tone = "good" });
            if (s.S("runtime") is { Length: > 0 } rt) row.Children.Add(new Badge { Text = rt, Tone = "neutral", Glyph = "\uE8EA" });
            var card = new SettingsCard { Header = s.S("name") ?? "Simulator", Content = row };
            SimsCard.Items.Add(card);
        }
        SimsCard.IsEnabled = sims.Count > 0;

        var ids = rep.A("identities").Items().ToList();
        IdsBadge.Set(ids.Count == 0 ? "None" : $"{ids.Count}", ids.Count == 0 ? "neutral" : "accent", ids.Count == 0 ? "" : "\uEB95");
        foreach (var i in ids) IdsCard.Items.Add(new SettingsCard { Header = i.S("name") ?? "Identity", Content = new TextBlock { Text = Short(i.S("hash")), Style = (Style)Application.Current.Resources["Note"], FontFamily = new Microsoft.UI.Xaml.Media.FontFamily("Cascadia Mono, Consolas") } });
        IdsCard.IsEnabled = ids.Count > 0;
    }
    static string Short(string? hash) => hash is { Length: > 8 } h ? h[..8] : hash ?? "";

    async void Check_Click(object s, RoutedEventArgs e)
    {
        CheckButton.IsEnabled = false;
        await MacTools.CheckDevTools();
        await Refresh();
    }
    // ---------- AI agents (Agents.cs) ----------
    bool rendering;
    string termAction = "install";

    async Task RefreshAgents()
    {
        var r = await Api.Get("/api/agent/settings");
        var v = r.Offline ? null : Agents.Settings(r.Json);
        AgentPermsCard.Items.Clear();
        McpCopyButton.IsEnabled = TermProfileButton.IsEnabled = v != null;
        if (v == null)
        {
            AgentBadge.Set(r.Offline ? "No connection" : "Not in this version", r.Offline ? "bad" : "neutral");
            AgentLogNote.Text = r.Offline ? Wsm.NoService : "Not available in this version of WSM.";
            AgentLogCard.Items.Clear();
            return;
        }
        McpCommandText.Text = v.McpCommand;
        ToolTipService.SetToolTip(McpCommandText, v.McpCommand);
        termAction = v.TerminalInstalled ? "remove" : "install";
        TermProfileText.Text = v.TerminalInstalled ? "Remove from Windows Terminal" : "Add to Windows Terminal";
        var master = v.Permissions.FirstOrDefault(p => p.Key == "mcp");
        AgentBadge.Set(master is { On: false } ? "Off" : "On", master is { On: false } ? "neutral" : "good");
        rendering = true;
        try
        {
            foreach (var p in v.Permissions)
            {
                var sw = new ToggleSwitch { IsOn = p.On, Tag = p.Key, IsEnabled = p.Enabled, OnContent = "On", OffContent = "Off" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(sw, p.Title);
                sw.Toggled += AgentSwitch_Toggled;
                AgentPermsCard.Items.Add(new SettingsCard { Header = p.Title, Description = p.Detail, Content = sw, IsEnabled = p.Enabled });
            }
        }
        finally { rendering = false; }
        await RefreshAgentLog();
    }

    async Task RefreshAgentLog()
    {
        var r = await Api.Get("/api/agent/activity?n=30");
        AgentLogCard.Items.Clear();
        if (!r.Ok) { AgentLogNote.Text = r.Offline ? Wsm.NoService : "Couldn't read the activity log."; return; }
        var items = Agents.Activity(r.Json, DateTimeOffset.UtcNow.ToUnixTimeMilliseconds());
        AgentLogNote.Text = Agents.ActivityNote(items.Count);
        foreach (var a in items)
            AgentLogCard.Items.Add(new SettingsCard
            {
                Header = a.Title, Description = a.Detail,
                Content = a.Ok ? null : new Badge { Text = "Failed", Tone = "bad" },
            });
        AgentLogCard.IsEnabled = items.Count > 0;
    }

    async void AgentSwitch_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering || s is not ToggleSwitch { Tag: string key } t) return;
        t.IsEnabled = false;
        var r = await Api.Post("/api/agent/settings", Agents.Toggle(key, t.IsOn));
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "That didn't save.", InfoBarSeverity.Error);
        await RefreshAgents();
    }
    async void TermProfile_Click(object s, RoutedEventArgs e)
    {
        TermProfileButton.IsEnabled = false;
        var action = termAction;
        var r = await Api.Post("/api/agent/terminal", new JsonObject { ["action"] = action });
        if (r.Ok) Ui.Toast(Agents.TerminalDone(action), InfoBarSeverity.Success);
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "That didn't work.", InfoBarSeverity.Error);
        await RefreshAgents();
    }
    void McpCopy_Click(object s, RoutedEventArgs e) => Ui.Copy(McpCommandText.Text, "Command copied. Paste it in a terminal.");
    async void AgentLogRefresh_Click(object s, RoutedEventArgs e) => await RefreshAgentLog();

    void CopySsh_Click(object s, RoutedEventArgs e) => Ui.Copy("ssh wsm", "SSH command copied.");
    async void Terminal_Click(object s, RoutedEventArgs e) => await MacTools.OpenTerminal();
}
