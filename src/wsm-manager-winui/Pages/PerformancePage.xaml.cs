using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
using System.Text.Json.Nodes;
namespace WsmManager.Pages;
public sealed partial class PerformancePage : Page
{
    readonly DispatcherTimer timer = new() { Interval = TimeSpan.FromSeconds(2.5) };
    bool loading;
    public PerformancePage() { InitializeComponent(); timer.Tick += async (_, _) => await RefreshAsync(); }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        timer.Start(); await RefreshAsync();
        loading = true; var i = await Api.GetAsync("/api/settings/idle-shutdown");
        Idle.IsOn = (bool?)i?["enabled"] ?? false; loading = false;
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => timer.Stop();
    async Task RefreshAsync()
    {
        var vm = await Api.GetAsync("/api/vm/status"); var w = await Api.GetAsync("/api/windows") as JsonArray;
        var mb = (double?)vm?["working_set_mb"]; var up = (double?)vm?["uptime_ms"] ?? 0;
        MemV.Text = mb is > 0 ? $"{mb / 1024:0.0} GB" : "–";
        UpV.Text = up > 0 ? TimeSpan.FromMilliseconds(up).ToString(@"d\.hh\:mm") : "–";
        Open.Text = w == null ? "–" : w.Count.ToString();
    }
    async void Idle_Toggled(object s, RoutedEventArgs e)
    {
        if (loading) return;
        await Api.PostAsync("/api/settings/idle-shutdown", Idle.IsOn ? "on" : "off");
    }
}
