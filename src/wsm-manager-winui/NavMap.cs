namespace WsmManager;

// The Manager's six pages and where each former page now lives (pure: tests/manager-winui/unit). The pages were
// merged in Dec 2026; every old page tag and title still works (--page, the tray's --snapshots, the title-bar search,
// the command palette, code that calls Navigate("Network")) and lands on the new page, scrolled to its section.
//
//   Apps                    = Library (apps) + Developer (developer)                    tabs: the apps grid scrolls by itself
//   Mac                     = Running (running) + Desktop (desktop) + Snapshots (snapshots)
//   Resources               = Performance (performance) + Memory (memory) + disk space (storage)
//   Files & Network         = Files (files) + Network (network) + Links (links)
//   Devices & Notifications = Devices (devices) + Notifications (notifications)
//   Settings                = General (general) + Mac settings (mac) + Configuration (configuration), with a search box
public static class NavMap
{
    public readonly record struct Target(string Tag, string? Section);

    // The navigation pane, in order: tag, title.
    public static readonly (string Tag, string Title)[] Pages =
    {
        ("Apps", "Apps"), ("Mac", "Mac"), ("Resources", "Resources"), ("FilesNetwork", "Files & Network"),
        ("DevicesNotifications", "Devices & Notifications"), ("Settings", "Settings"),
    };
    public const string Default = "Apps";

    // Former page tag, its title, the new page and section.
    public static readonly (string OldTag, string OldTitle, string Tag, string Section)[] Moved =
    {
        ("Library", "Apps", "Apps", "apps"),
        ("Developer", "Developer", "Apps", "developer"),
        ("Running", "Running on the Mac", "Mac", "running"),
        ("Desktop", "Desktop", "Mac", "desktop"),
        ("Snapshots", "Snapshots", "Mac", "snapshots"),
        ("Performance", "Performance", "Resources", "performance"),
        ("Memory", "Memory", "Resources", "memory"),
        ("Files", "Files", "FilesNetwork", "files"),
        ("Network", "Network", "FilesNetwork", "network"),
        ("Links", "Links", "FilesNetwork", "links"),
        ("Devices", "Devices", "DevicesNotifications", "devices"),
        ("Notifications", "Notifications", "DevicesNotifications", "notifications"),
        ("Settings", "General", "Settings", "general"),
        ("MacSettings", "Mac settings", "Settings", "mac"),
        ("Configuration", "Configuration", "Settings", "configuration"),
    };

    // Sections that never were a page of their own (no old tag): page, section, label.
    public static readonly (string Tag, string Section, string Label)[] Added =
    {
        ("Resources", "storage", "Disk space"),
        ("Settings", "macos27", "macOS 27"),
    };

    // A page tag or title, new or old, any case (also "Settings/mac" for a section): where to go. Null if unknown.
    // A new page's own tag or title wins over an old one ("Apps" is the Apps page; "Settings" the Settings page).
    public static Target? Resolve(string? name)
    {
        if (string.IsNullOrWhiteSpace(name)) return null;
        name = name.Trim();
        var slash = name.IndexOf('/');
        if (slash > 0)
        {
            var page = Resolve(name[..slash]);
            var sec = name[(slash + 1)..];
            if (page is not { } p) return null;
            var known = Moved.Select(m => (m.Tag, m.Section)).Concat(Added.Select(a => (a.Tag, a.Section)))
                             .FirstOrDefault(m => m.Tag == p.Tag && m.Section.Equals(sec, StringComparison.OrdinalIgnoreCase));
            return new Target(p.Tag, known.Section ?? p.Section);
        }
        foreach (var p in Pages)
            if (p.Tag.Equals(name, StringComparison.OrdinalIgnoreCase) || p.Title.Equals(name, StringComparison.OrdinalIgnoreCase))
                return new Target(p.Tag, null);
        foreach (var m in Moved)
            if (m.OldTag.Equals(name, StringComparison.OrdinalIgnoreCase) || m.OldTitle.Equals(name, StringComparison.OrdinalIgnoreCase))
                return new Target(m.Tag, m.Section);
        // A few more names people use.
        return name.ToLowerInvariant() switch
        {
            "library" or "home" => new Target("Apps", "apps"),
            "files & network" or "files and network" or "network & files" => new Target("FilesNetwork", null),
            "devices & notifications" or "devices and notifications" => new Target("DevicesNotifications", null),
            "storage" or "disk space" or "free up space" => new Target("Resources", "storage"),
            "glass" or "liquid glass" or "sip" => new Target("Settings", "mac"),
            _ => null,
        };
    }

    public static string Title(string tag) => Pages.FirstOrDefault(p => p.Tag == tag).Title ?? tag;
}
