using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Pages;

public sealed partial class DeveloperPage : Page
{
    public DeveloperPage() => InitializeComponent();
    void CopySsh_Click(object s, RoutedEventArgs e) => Ui.Copy("ssh wsm", "SSH command copied.");
}
