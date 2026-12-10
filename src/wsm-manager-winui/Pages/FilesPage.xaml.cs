using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

public sealed partial class FilesPage : Page
{
    bool rendering;
    string path = Diagnostics.MacFilesPath;

    public FilesPage() => InitializeComponent();
    protected override async void OnNavigatedTo(NavigationEventArgs e) => await Refresh();

    async Task Refresh()
    {
        var share = await Api.Get("/api/share");
        if (share.Json.Bn("enabled") is bool on)
        {
            rendering = true; ShareSwitch.IsOn = on; rendering = false;
            ShareBadge.Set(on ? "On" : "Off", on ? "good" : "neutral");
        }
        else ShareBadge.Set(share.Offline ? "No connection" : "Unknown", share.Offline ? "bad" : "neutral");
        ShareSwitch.IsEnabled = !share.Offline;
        // Mac Files (wsmfs). GET /api/files/status {running, path, installed, mac_running, counters}; an older wsmd has no endpoint.
        var r = await Api.Get("/api/files/status");
        var s = r.Status is >= 200 and < 300 ? r.Json : null;
        bool live = s.Bn("running") != null, running = s.B("running");
        bool installed = s.B("installed", true), macOn = s.B("mac_running", true);
        SoonTag.Visibility = live ? Visibility.Collapsed : Visibility.Visible;
        OpenButton.IsEnabled = live;
        StartButton.IsEnabled = live && !running && installed && macOn;
        StopButton.IsEnabled = live && running;
        var reads = s.N("counters").N("reads") != null ? s.N("counters").I("reads") : -1;
        if (!live) ProviderBadge.Set("Coming soon", "neutral", "\uE753");
        else if (!installed) ProviderBadge.Set("Not installed", "bad");
        else if (running) ProviderBadge.Set(reads >= 0 ? $"Mounted · {reads:N0} reads" : "Mounted", "good", "\uE73E");
        else if (!macOn) ProviderBadge.Set("Mac is off", "neutral", "\uE708");
        else ProviderBadge.Set("Stopped", "busy", "\uE71A");
        ProviderCard.Note(!live ? "For now: wsmfs mount in a terminal."
            : !installed ? "wsmfs.exe isn't installed next to WSM."
            : running ? null : macOn ? "The folder is empty until it starts." : "Start macOS first.");
        if (live && s.S("path") is { Length: > 0 } p) path = p;
        PathText.Text = path;
        await RefreshClipboard();
        await RefreshNfs();
    }

    // GET /api/clipboard {shared, mac, to_mac_ms_ago, from_mac_ms_ago}; -1 means nothing crossed yet this session.
    async Task RefreshClipboard()
    {
        var r = await Api.Get("/api/clipboard");
        if (r.Offline || r.Json.Bn("shared") == null) { ClipBadge.Set(r.Offline ? "No connection" : "On", r.Offline ? "bad" : "good"); return; }
        bool on = r.Json.S("mac") == "running";
        ClipBadge.Set(on ? "On" : "Mac is off", on ? "good" : "neutral", on ? "" : "\uE708");
        double to = r.Json.D("to_mac_ms_ago", -1), from = r.Json.D("from_mac_ms_ago", -1);
        ToMacBadge.Text = "To Mac " + MacTools.Ago(to); ToMacBadge.Visibility = to >= 0 ? Visibility.Visible : Visibility.Collapsed;
        FromMacBadge.Text = "From Mac " + MacTools.Ago(from); FromMacBadge.Visibility = from >= 0 ? Visibility.Visible : Visibility.Collapsed;
    }


    // ---- Windows folders in macOS at full speed (wsmfs). GET/POST /api/wsmfs; the file server applies the list within about a second. ----
    sealed record NfsShare(string Name, string Path, bool Ro);
    readonly List<NfsShare> nfsShares = new();
    readonly List<string> nfsExtra = new();
    bool nfsAllDrives, nfsProtect = true, nfsRo, nfsInstalled;
    string nfsDriveSpec = "";
    List<string> nfsDrives = new();

    async Task RefreshNfs()
    {
        var r = await Api.Get("/api/wsmfs");
        if (r.Offline || r.Json.S("config") is not { } text)
        {
            NfsBadge.Set(r.Offline ? "No connection" : "Needs a newer WSM service", "neutral");
            NfsAdd.IsEnabled = NfsAllDrives.IsEnabled = NfsProtect.IsEnabled = NfsRo.IsEnabled = false;
            return;
        }
        nfsInstalled = r.Json.B("installed");
        nfsDrives = r.Json.A("drives").Items().Select(i => i?.ToString() ?? "").Where(x => x.Length > 0).ToList();
        NfsParse(text);
        RenderNfs();
    }
    void NfsParse(string text)
    {
        nfsShares.Clear(); nfsExtra.Clear(); nfsAllDrives = false; nfsDriveSpec = ""; nfsProtect = true; nfsRo = false;
        foreach (var raw in text.Split('\n'))
        {
            var line = raw.Trim(); if (line.Length == 0 || line[0] == '#') continue;
            int eq = line.IndexOf('='); if (eq < 1) continue;
            string k = line[..eq], v = line[(eq + 1)..];
            if (k == "share") { int a = v.IndexOf('|'), b = v.LastIndexOf('|'); if (a > 0 && b > a) nfsShares.Add(new NfsShare(v[..a], v[(a + 1)..b], v[(b + 1)..] == "ro")); }
            else if (k == "all_drives") { nfsAllDrives = v != "0" && v.Length > 0; nfsDriveSpec = v.Length > 1 && v != "0" ? v : ""; }
            else if (k == "protect_system") nfsProtect = v != "0";
            else if (k == "read_only") nfsRo = v == "1";
            else if (k == "protect") nfsExtra.Add(line);
        }
    }
    string NfsText()
    {
        var sb = new System.Text.StringBuilder();
        sb.Append("# Written by WSM Manager (Files > Windows folders in macOS).\n");
        sb.Append("all_drives=").Append(nfsAllDrives ? (nfsDriveSpec.Length > 0 ? nfsDriveSpec : "1") : "0").Append('\n');
        sb.Append("protect_system=").Append(nfsProtect ? 1 : 0).Append('\n').Append("read_only=").Append(nfsRo ? 1 : 0).Append('\n');
        foreach (var s in nfsShares) sb.Append("share=").Append(s.Name).Append('|').Append(s.Path).Append('|').Append(s.Ro ? "ro" : "rw").Append('\n');
        foreach (var l in nfsExtra) sb.Append(l).Append('\n');
        return sb.ToString();
    }
    async Task<bool> NfsSave()
    {
        var r = await Api.Post("/api/wsmfs", NfsText());
        if (r.Ok) return true;
        Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't save the folder list.", InfoBarSeverity.Error);
        return false;
    }
    void NfsMessage(string t) { NfsMsg.Text = t; NfsMsg.Visibility = t.Length > 0 ? Visibility.Visible : Visibility.Collapsed; }
    void RenderNfs()
    {
        rendering = true;
        try
        {
            NfsBadge.Set(nfsInstalled ? "Native speed" : "Not installed", nfsInstalled ? "good" : "neutral", nfsInstalled ? "\uE73E" : "\uE753");
            NfsCard.Description = nfsInstalled ? "They appear in macOS under /Volumes/Windows. Changes apply within a second while macOS runs."
                : "The native file driver isn't installed in this Mac yet (packaging/qemu/virtio-fs-wsm/real-mac/install-real-mac.ps1). The list is kept for then.";
            NfsAllDrives.Visibility = nfsAllDrives ? Visibility.Collapsed : Visibility.Visible;
            NfsAdd.IsEnabled = NfsAllDrives.IsEnabled = NfsProtect.IsEnabled = NfsRo.IsEnabled = true;
            NfsProtect.IsOn = nfsProtect; NfsRo.IsOn = nfsRo;
            NfsCard.Items.Clear();
            if (nfsAllDrives)
            {
                var stop = new Button { Content = "Stop sharing" };
                stop.Click += async (_, _) => { stop.IsEnabled = false; nfsAllDrives = false; nfsDriveSpec = ""; if (await NfsSave()) Ui.Toast("Stopped sharing the drives."); await RefreshNfs(); };
                NfsCard.Items.Add(new SettingsCard { Header = "All Windows drives", Description = nfsDrives.Count > 0 ? string.Join(", ", nfsDrives) : "No fixed drives found", HeaderIcon = new FontIcon { Glyph = "\uEDA2" }, Content = stop });
            }
            foreach (var s in nfsShares.ToList())
            {
                var ro = new Button { Content = s.Ro ? "Allow changes" : "Make read only" };
                ro.Click += async (_, _) =>
                {
                    int i = nfsShares.FindIndex(x => x.Name == s.Name); if (i < 0) return;
                    nfsShares[i] = s with { Ro = !s.Ro };
                    if (!await NfsSave()) nfsShares[i] = s;
                    await RefreshNfs();
                };
                var rm = new Button { Content = "Remove" };
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(rm, $"Stop sharing {s.Name}");
                rm.Click += async (_, _) =>
                {
                    rm.IsEnabled = false; nfsShares.RemoveAll(x => x.Name == s.Name);
                    if (await NfsSave()) Ui.Toast($"Removed {s.Name}.");
                    await RefreshNfs();
                };
                NfsCard.Items.Add(new SettingsCard { Header = s.Name, Description = s.Path + (s.Ro ? " · read only" : ""), HeaderIcon = new FontIcon { Glyph = "\uE8B7" },
                    Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Children = { ro, rm } } });
            }
            if (!nfsAllDrives && nfsShares.Count == 0)
                NfsCard.Items.Add(new SettingsCard { Header = "Nothing is shared with the Mac", Description = "Add a folder or share all drives." });
        }
        finally { rendering = false; }
    }
    async void NfsAdd_Click(object s, RoutedEventArgs e)
    {
        var path = NfsPath.Text.Trim().Replace('/', '\\');
        path = System.Text.RegularExpressions.Regex.IsMatch(path, @"^[A-Za-z]:\\*$") ? path[..2] + "\\" : path.TrimEnd('\\');
        bool ok = System.Text.RegularExpressions.Regex.IsMatch(path, @"^[A-Za-z]:\\") || System.Text.RegularExpressions.Regex.IsMatch(path, @"^\\\\[^\\]+\\[^\\]+");
        if (!ok) { NfsMessage("Enter a full Windows path such as D:\\ or C:\\Users\\you\\Code."); NfsPath.Focus(FocusState.Programmatic); return; }
        var name = NfsName.Text.Trim();
        if (name.Length == 0) name = path.TrimEnd('\\').Split('\\').Last().TrimEnd(':');
        if (name.Length == 0 || name.Length > 40 || name.IndexOfAny(new[] { '\\', '/', ':', '*', '?', '"', '<', '>', '|' }) >= 0)
        { NfsMessage("Pick a name without these characters: \\ / : * ? \" < > |"); NfsName.Focus(FocusState.Programmatic); return; }
        if (nfsShares.Any(x => string.Equals(x.Name, name, StringComparison.OrdinalIgnoreCase))) { NfsMessage($"There is already a folder called {name}."); return; }
        bool ro = (NfsMode.SelectedItem as ComboBoxItem)?.Tag as string == "ro";
        NfsAdd.IsEnabled = false; NfsMessage("");
        nfsShares.Add(new NfsShare(name, path, ro));
        if (await NfsSave()) { NfsPath.Text = NfsName.Text = ""; Ui.Toast($"Added {name}."); }
        else nfsShares.RemoveAt(nfsShares.Count - 1);
        await RefreshNfs();
    }
    async void NfsAllDrives_Click(object s, RoutedEventArgs e)
    {
        nfsAllDrives = true;
        if (await NfsSave()) Ui.Toast("Sharing all drives."); else nfsAllDrives = false;
        await RefreshNfs();
    }
    async void NfsProtect_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        nfsProtect = NfsProtect.IsOn; if (!await NfsSave()) nfsProtect = !nfsProtect;
        await RefreshNfs();
    }
    async void NfsRo_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        nfsRo = NfsRo.IsOn; if (!await NfsSave()) nfsRo = !nfsRo;
        await RefreshNfs();
    }

    async Task FilesCall(string action)
    {
        StartButton.IsEnabled = StopButton.IsEnabled = false;
        await MacTools.Files(action);
        await Refresh();
    }
    void CopyPath_Click(object s, RoutedEventArgs e) => Ui.Copy(path, "Path copied.");
    async void Open_Click(object s, RoutedEventArgs e) => await FilesCall("open");
    async void Start_Click(object s, RoutedEventArgs e) => await FilesCall("start");
    async void Stop_Click(object s, RoutedEventArgs e) => await FilesCall("stop");

    async void Share_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        ShareSwitch.IsEnabled = false;
        var r = await Api.Post("/api/share", ShareSwitch.IsOn ? "on" : "off");
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : "Couldn't change the setting.", InfoBarSeverity.Error);
        await Refresh();
    }
    async void ShowInFinder_Click(object s, RoutedEventArgs e)
    {
        var r = await Api.Post("/api/fs/open", "", Api.Slow);
        if (!r.Ok) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't open Finder.", InfoBarSeverity.Error);
    }
}
