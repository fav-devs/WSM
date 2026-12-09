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
        // Mac Files (wsmfs): wsmd has no endpoint for it yet. When GET /api/files/status exists the buttons light up.
        var r = await Api.Get("/api/files/status");
        var s = r.Status is >= 200 and < 300 ? r.Json : null;
        bool live = s.Bn("running") != null;
        SoonTag.Visibility = live ? Visibility.Collapsed : Visibility.Visible;
        OpenButton.IsEnabled = live;
        StartButton.IsEnabled = live && !s.B("running");
        StopButton.IsEnabled = live && s.B("running");
        ProviderBadge.Set(!live ? "Coming soon" : s.B("running") ? "Running" : "Stopped", !live ? "neutral" : s.B("running") ? "good" : "busy", !live ? "\uE753" : "");
        ProviderCard.Note(live ? (s.B("running") ? null : "The folder is empty until it starts.") : "For now: wsmfs mount in a terminal.");
        if (live && s.S("path") is { Length: > 0 } p) path = p;
        PathText.Text = path;
    }

    async Task FilesCall(string action, string ok)
    {
        var r = await Api.Post("/api/files/" + action, "", Api.Slow);
        Ui.Toast(r.Ok ? ok : r.Offline ? Wsm.NoService : r.Error ?? "That didn't work.", r.Ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
        await Refresh();
    }
    void CopyPath_Click(object s, RoutedEventArgs e) => Ui.Copy(path, "Path copied.");
    async void Open_Click(object s, RoutedEventArgs e) => await FilesCall("open", "Opening the WSM Mac folder.");
    async void Start_Click(object s, RoutedEventArgs e) => await FilesCall("start", "Starting the file provider.");
    async void Stop_Click(object s, RoutedEventArgs e) => await FilesCall("stop", "Stopped the file provider.");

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
