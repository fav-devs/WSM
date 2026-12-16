using WsmManager.Sections;
namespace WsmManager.Pages;

// The Mac page: what runs on the Mac (Running), the Mac desktop and full session (Desktop) and restore points
// (Snapshots), stacked in one column. Each section polls only while this page shows (SectionPage.Shown/Hidden).
public sealed partial class MacPage : SectionPage
{
    public MacPage()
    {
        InitializeComponent();
        Build("Mac", useTabs: false, searchable: false,
            new("running", "Running", () => new RunningSection()),
            new("desktop", "Desktop", () => new DesktopSection()),
            new("snapshots", "Snapshots", () => new SnapshotsSection()));
    }
}
