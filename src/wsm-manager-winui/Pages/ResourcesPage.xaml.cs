using WsmManager.Sections;
namespace WsmManager.Pages;

// Resources: what macOS takes from this PC. CPU cores and memory with the resource governor (share of this PC, sleep
// when idle, resource profiles), adaptive memory (the balloon: giving memory back to Windows), and disk space.
public sealed partial class ResourcesPage : SectionPage
{
    public ResourcesPage()
    {
        InitializeComponent();
        Build("Resources", useTabs: false, searchable: false,
            new("performance", "Performance", () => new PerformanceSection()),
            new("memory", "Memory", () => new MemorySection()),
            new("storage", "Disk space", () => new StorageSection()));
    }
}
