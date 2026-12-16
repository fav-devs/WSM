using WsmManager.Sections;
namespace WsmManager.Pages;

// Files & Network: the shared folders, the Mac's network and port forwards, and where links open (NavMap.cs).
public sealed class FilesNetworkPage : SectionPage
{
    public FilesNetworkPage() => Build("Files & Network", useTabs: false, searchable: false,
        new("files", "Files", new FilesSection()),
        new("network", "Network", new NetworkSection()),
        new("links", "Links", new LinksSection()));
}
