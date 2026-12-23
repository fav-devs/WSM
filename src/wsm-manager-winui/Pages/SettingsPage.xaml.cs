using WsmManager.Sections;
namespace WsmManager.Pages;

// Settings: General + Mac settings + macOS 27 + Configuration (NavMap.cs), stacked, with a search box over every setting.
public sealed partial class SettingsPage : SectionPage
{
    public SettingsPage()
    {
        InitializeComponent();
        Build("Settings", useTabs: false, searchable: true,
            new("general", "General", () => new GeneralSection()),
            new("mac", "Mac", () => new MacSettingsSection()),
            new("macos27", "macOS 27", () => new Macos27Section()),
            new("configuration", "Configuration", () => new ConfigurationSection()));
    }
}
