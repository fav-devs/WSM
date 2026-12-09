using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;
public record AppItem(string Id, string Name, BitmapImage Icon);
public sealed partial class LibraryPage : Page
{
    readonly DispatcherTimer timer = new() { Interval = TimeSpan.FromSeconds(2.5) };
    string state = "";
    public LibraryPage() { InitializeComponent(); timer.Tick += async (_, _) => await RefreshAsync(); }
    protected override async void OnNavigatedTo(NavigationEventArgs e) { timer.Start(); await LoadAppsAsync(); await RefreshAsync(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => timer.Stop();
    async Task LoadAppsAsync()
    {
        var a = await Api.GetAsync("/api/apps") as System.Text.Json.Nodes.JsonArray;
        if (a == null) return;
        Grid.ItemsSource = a.Select(n => new AppItem((string)n!["id"]!, (string)n["name"]!,
            new BitmapImage(new Uri("http://127.0.0.1:17421/api/apps/icon?id=" + Uri.EscapeDataString((string)n["id"]!) + "&size=64")))).ToList();
    }
    async Task RefreshAsync()
    {
        var vm = await Api.GetAsync("/api/vm/status");
        state = vm == null ? "unreachable" : (string?)vm["state"] ?? "";
        (Status.Severity, Status.Title, Status.Message, PowerBtn.Content, PowerBtn.IsEnabled) = state switch
        {
            "ready" => (InfoBarSeverity.Success, "macOS is running", "Open an app below.", "Sleep", true),
            "paused" => (InfoBarSeverity.Informational, "macOS is resting", "It wakes when you open an app.", "Wake", true),
            "stopped" => (InfoBarSeverity.Informational, "macOS is shut down", "Start it to use Mac apps.", "Start", true),
            "unreachable" => (InfoBarSeverity.Error, "WSM isn't responding", "The background service isn't running.", "Sleep", false),
            _ => (InfoBarSeverity.Warning, "macOS is starting", "This takes a minute.", "Sleep", false),
        };
    }
    async void Power_Click(object s, RoutedEventArgs e) { await Api.PostAsync(state == "ready" ? "/api/vm/sleep" : "/api/vm/start"); await RefreshAsync(); }
    async void Grid_ItemClick(object s, ItemClickEventArgs e) { if (e.ClickedItem is AppItem a) await Api.PostAsync("/api/apps/launch", a.Id); }
}
