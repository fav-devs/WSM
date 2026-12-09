using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;
public sealed partial class SettingsPage : Page
{
    bool loading;
    public SettingsPage() { InitializeComponent(); }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        loading = true; var a = await Api.GetAsync("/api/settings/auto-start");
        Auto.IsOn = (bool?)a?["enabled"] ?? false; Auto.IsEnabled = a != null; loading = false;
    }
    async void Auto_Toggled(object s, RoutedEventArgs e) { if (!loading) await Api.PostAsync("/api/settings/auto-start", Auto.IsOn ? "on" : "off"); }
    async void Update_Click(object s, RoutedEventArgs e) { var r = await Api.PostAsync("/api/update/check"); Result.Text = r == null ? "Couldn't reach WSM." : "Checked for updates."; }
    async void Logs_Click(object s, RoutedEventArgs e) { var r = await Api.PostAsync("/api/diagnostics/export"); Result.Text = r == null ? "Couldn't reach WSM." : ((string?)r["path"] ?? "Saved."); }
}
