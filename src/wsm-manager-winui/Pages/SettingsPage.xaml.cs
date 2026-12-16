using WsmManager.Sections;
namespace WsmManager.Pages;

// Settings: General + Mac settings + Configuration (NavMap.cs), stacked, with a search box over every setting.
public sealed partial class SettingsPage : SectionPage
{
    public SettingsPage()
    {
        InitializeComponent();
        Build("Settings", useTabs: false, searchable: true,
            new("general", "General", () => new GeneralSection()),
            new("mac", "Mac", () => new MacSettingsSection()),
            new("configuration", "Configuration", () => new ConfigurationSection()));
    }
}
