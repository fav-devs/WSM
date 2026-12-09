using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;
public sealed partial class FilesPage : Page
{
    bool loading;
    public FilesPage() { InitializeComponent(); }
    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        loading = true;
        var s = await Api.GetAsync("/api/share");
        Drives.IsEnabled = s != null;
        Drives.IsOn = (bool?)s?["windows_drives"] ?? (bool?)s?["drives"] ?? false;
        PathCard.Description = (string?)s?["path"] ?? "";
        loading = false;
    }
    async void Drives_Toggled(object s, RoutedEventArgs e)
    {
        if (loading) return;
        await Api.PostAsync("/api/share", new System.Text.Json.Nodes.JsonObject { ["windows_drives"] = Drives.IsOn }.ToJsonString());
    }
    void Copy_Click(object s, RoutedEventArgs e)
    {
        var p = new Windows.ApplicationModel.DataTransfer.DataPackage(); p.SetText(PathCard.Description as string ?? "");
        Windows.ApplicationModel.DataTransfer.Clipboard.SetContent(p);
    }
}
