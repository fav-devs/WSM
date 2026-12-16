using WsmManager.Sections;
namespace WsmManager.Pages;

// The Apps page, the Manager's front page: the Mac apps (shelf, install, updates) and Developer (builds, Xcode,
// simulators, sim tools, agents) as two tabs, since the apps grid scrolls by itself and needs the whole height.
// Only the picked tab is Shown (SectionPage), so each polls only while it is on screen.
public sealed partial class AppsPage : SectionPage
{
    public AppsPage()
    {
        InitializeComponent();
        Build("Apps", useTabs: true, searchable: false,
            new("apps", "Apps", () => new LibrarySection()),
            new("developer", "Developer", () => new DeveloperSection()));
    }
}
