using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

public sealed partial class FilesPage : Page
{
    bool rendering;
    string path = Diagnostics.MacFilesPath;

    public FilesPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await Refresh();

    async Task Refresh()
    {
        var share = await Api.Get("/api/share");
        if (share.Json.Bn("enabled") is bool on)
        {
            rendering = true; ShareSwitch.IsOn = on; rendering = false;
            ShareBadge.Set(on ? "On" : "Off", on ? "good" : "neutral");
        }
        else ShareBadge.Set(share.Offline ? "No connection" : "Unknown", share.Offline ? "bad" : "neutral");
        ShareSwitch.IsEnabled = !share.Offline;
        // Mac Files (wsmfs). GET /api/files/status {running, path, installed, mac_running, counters}; an older wsmd has no endpoint.
        var r = await Api.Get("/api/files/status");
        var s = r.Status is >= 200 and < 300 ? r.Json : null;
        bool live = s.Bn("running") != null, running = s.B("running");
        bool installed = s.B("installed", true), macOn = s.B("mac_running", true);
        SoonTag.Visibility = live ? Visibility.Collapsed : Visibility.Visible;
        OpenButton.IsEnabled = live;
        StartButton.IsEnabled = live && !running && installed && macOn;
        StopButton.IsEnabled = live && running;
        var reads = s.N("counters").N("reads") != null ? s.N("counters").I("reads") : -1;
        if (!live) ProviderBadge.Set("Coming soon", "neutral", "\uE753");
        else if (!installed) ProviderBadge.Set("Not installed", "bad");
        else if (running) ProviderBadge.Set(reads >= 0 ? $"Mounted · {reads:N0} reads" : "Mounted", "good", "\uE73E");
        else if (!macOn) ProviderBadge.Set("Mac is off", "neutral", "\uE708");
        else ProviderBadge.Set("Stopped", "busy", "\uE71A");
        ProviderCard.Note(!live ? "For now: wsmfs mount in a terminal."
            : !installed ? "wsmfs.exe isn't installed next to WSM."
            : running ? null : macOn ? "The folder is empty until it starts." : "Start macOS first.");
        if (live && s.S("path") is { Length: > 0 } p) path = p;
        PathText.Text = path;
        await RefreshClipboard();
    }

    // GET /api/clipboard {shared, mac, to_mac_ms_ago, from_mac_ms_ago}; -1 means nothing crossed yet this session.
    async Task RefreshClipboard()
    {
        var r = await Api.Get("/api/clipboard");
        if (r.Offline || r.Json.Bn("shared") == null) { ClipBadge.Set(r.Offline ? "No connection" : "On", r.Offline ? "bad" : "good"); return; }
        bool on = r.Json.S("mac") == "running";
        ClipBadge.Set(on ? "On" : "Mac is off", on ? "good" : "neutral", on ? "" : "\uE708");
        double to = r.Json.D("to_mac_ms_ago", -1), from = r.Json.D("from_mac_ms_ago", -1);
        ToMacBadge.Text = "To Mac " + MacTools.Ago(to); ToMacBadge.Visibility = to >= 0 ? Visibility.Visible : Visibility.Collapsed;
        FromMacBadge.Text = "From Mac " + MacTools.Ago(from); FromMacBadge.Visibility = from >= 0 ? Visibility.Visible : Visibility.Collapsed;
    }

    async Task FilesCall(string action)
    {
        StartButton.IsEnabled = StopButton.IsEnabled = false;
        await MacTools.Files(action);
        await Refresh();
    }
    void CopyPath_Click(object s, RoutedEventArgs e) => Ui.Copy(path, "Path copied.");
    async void Open_Click(object s, RoutedEventArgs e) => await FilesCall("open");
    async void Start_Click(object s, RoutedEventArgs e) => await FilesCall("start");
    async void Stop_Click(object s, RoutedEventArgs e) => await FilesCall("stop");

    async void Share_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        ShareSwitch.IsEnabled = false;
        var r = await Api.Post("/api/share", ShareSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        await Refresh();
    }
    async void ShowInFinder_Click(object s, RoutedEventArgs e)
    {
        var r = await Api.Post("/api/fs/open", "", Api.Slow);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't open Finder.", InfoBarSeverity.Error);
    }
}
