using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
using System.Text.Json.Nodes;
namespace WsmManager.Pages;
public sealed partial class DesktopPage : Page
{
    bool loading;
    public DesktopPage() { InitializeComponent(); }
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await LoadAsync();
    async Task LoadAsync()
    {
        loading = true;
        var d = await Api.GetAsync("/api/desktop");
        Unavail.IsOpen = d == null;
        OpenCard.IsEnabled = FsCard.IsEnabled = d != null;
        DeskSwitch.IsOn = (bool?)d?["active"] ?? false;
        FsSwitch.IsOn = (bool?)d?["fullscreen"] ?? false;
        loading = false;
    }
    async void Desk_Toggled(object s, RoutedEventArgs e)
    {
        if (loading) return;
        // The daemon resets omitted fields, so send the whole configuration.
        var body = new JsonObject { ["action"] = DeskSwitch.IsOn ? "open" : "close", ["fullscreen"] = FsSwitch.IsOn };
        await Api.PostAsync("/api/desktop", body.ToJsonString()); await LoadAsync();
    }
    async void Fs_Toggled(object s, RoutedEventArgs e)
    {
        if (loading || !DeskSwitch.IsOn) return;
        await Api.PostAsync("/api/desktop", new JsonObject { ["action"] = "open", ["fullscreen"] = FsSwitch.IsOn }.ToJsonString()); await LoadAsync();
    }
}
