using Microsoft.UI.Xaml;
namespace WsmManager;
public partial class App : Application
{
    public static MainWindow? Main;
    public App() { InitializeComponent(); }
    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        // Same switches as WsmManager.exe: --settings opens Settings, --setup the setup wizard.
        var argv = Environment.GetCommandLineArgs();
        Main = new MainWindow(argv.Contains("--settings"), argv.Contains("--setup"));
        Main.Activate();
    }
}
