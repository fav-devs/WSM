using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

public sealed partial class FilesPage : Page
{
    bool rendering;
    string path = Diagnostics.MacFilesPath;
    readonly DispatcherTimer poll = new() { Interval = TimeSpan.FromSeconds(2) };
    bool polling, macAction;      // macAction: a start/stop/open is in flight (wsmd answers one request at a time)

    public FilesPage()
    {
        InitializeComponent();
        poll.Tick += async (_, _) => { if (polling || macAction) return; polling = true; try { await RefreshMacfs(); } finally { polling = false; } };
    }
    protected override async void OnNavigatedTo(NavigationEventArgs e) { await Refresh(); poll.Start(); }
    protected override void OnNavigatedFrom(NavigationEventArgs e) => poll.Stop();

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
        await RefreshMacfs();
        await RefreshClipboard();
        await RefreshNfs();
    }

    // ---- Mac files in Explorer (macfs, docs/mac-in-windows.md). GET /api/macfs {installed, winfsp, running, rev_device, mac_running,
    // elevated, custom, config, start_error, status}; status is the service's own status object (state, mount, mounted, exports, guest{need_fda,
    // no_user, config_bad, message}, error) or null when it isn't running. POST /api/macfs/config takes macfs.conf as text; /start, /stop, /open.
    sealed record MacFolder(string Name, string Path, bool Ro);
    readonly List<MacFolder> macFolders = new();
    bool macEnabled = true, macHome = true, macDisk, macRo, macHide = true, macDirty, macSaving;
    string macMount = "M:", macUser = "", macLoaded = "\0";
    bool macInstalled, macWinfsp, macRunning, macOn, macElevated;

    async Task RefreshMacfs()
    {
        var r = await Api.Get("/api/macfs");
        var j = r.Status is >= 200 and < 300 ? r.Json : null;
        if (r.Offline || j.Bn("installed") == null)
        {
            MacfsBadge.Set(r.Offline ? "No connection" : "Needs a newer WSM service", r.Offline ? "bad" : "neutral");
            MacfsCard.Header = r.Offline ? "No connection" : "Needs a newer WSM service";
            MacfsCard.Note(r.Offline ? "The WSM service isn't answering." : "Update WSM to use Mac files in Explorer.");
            OpenButton.IsEnabled = StartButton.IsEnabled = StopButton.IsEnabled = false;
            MacfsEditable(false);
            return;
        }
        macInstalled = j.B("installed"); macWinfsp = j.B("winfsp"); macRunning = j.B("running"); macOn = j.B("mac_running"); macElevated = j.B("elevated");
        var st = j.N("status");
        // The settings: taken from wsmd unless there are unsaved edits here.
        if (!macDirty && !macSaving && j.S("config") is { } text && text != macLoaded) { macLoaded = text; MacParse(text); RenderMacfs(); }
        MacfsEditable(true);

        var mount = macRunning && st.S("mount") is { Length: > 0 } m ? m : macMount;
        path = mount.Length == 2 ? mount + "\\" : mount;
        PathText.Text = path;
        var (badge, tone, glyph, header, action) = MacDescribe(j, st);
        MacfsBadge.Set(badge, tone, glyph);
        MacfsCard.Header = header;
        MacfsCard.Note(action);
        StartButton.IsEnabled = macInstalled && macWinfsp && !macElevated && macOn && !macRunning;
        StopButton.IsEnabled = macRunning;
        OpenButton.IsEnabled = macRunning && st.B("mounted");
        ToolTipService.SetToolTip(StartButton, !macOn && macInstalled ? "Start macOS first. WSM doesn't start it for this." : null);
    }

    // Badge text, tone, glyph; the card's header; one line saying what to do.
    (string, string, string, string, string?) MacDescribe(System.Text.Json.Nodes.JsonNode? j, System.Text.Json.Nodes.JsonNode? st)
    {
        const string fda = "On the Mac: System Settings › Privacy & Security › Full Disk Access › enable WsmMacFS.";
        const string install = "Run packaging\\qemu\\virtio-fs-wsm\\real-mac\\install-macfs.ps1 once (it adds rev=on to vm.toml), then restart macOS.";
        bool rev = j.B("rev_device");
        if (!macInstalled) return ("Not installed", "neutral", "\uE753", "Not installed", "Run packaging\\qemu\\virtio-fs-wsm\\real-mac\\install-macfs.ps1 once.");
        if (macElevated) return ("Can't start", "bad", "", "WSM runs as administrator", "Explorer couldn't see a drive made by an administrator. Restart WSM normally.");
        if (!macWinfsp) return ("WinFsp missing", "bad", "", "WinFsp missing", "Install WinFsp from winfsp.dev, then press Start.");
        if (macRunning && st != null)
        {
            var g = st.N("guest");
            string state = st.S("state") ?? "", err = st.S("error") ?? "", msg = g.S("message") ?? "";
            var exports = string.Join(", ", st.A("exports").Items().Select(x => x.ToString()).Where(x => x.Length > 0));
            if (g.B("need_fda") && state is "live" or "no_guest") return ("Full Disk Access needed", "busy", "\uE72E", "Full Disk Access needed", fda);
            switch (state)
            {
                case "live":
                    if (g.B("no_user")) return ("Nobody logged in", "busy", "\uE77B", "Nobody is logged in on the Mac", "Log in on the Mac; Explorer shows that user's files.");
                    if (g.B("config_bad")) return ("Folder list refused", "bad", "", "The Mac refused the folder list", msg.Length > 0 ? msg : "Check the folders below and Save again.");
                    return ("Live", "good", "\uE73E", "Live", exports.Length > 0 ? $"{exports} in {path}" : null);
                case "no_guest": return ("Mac daemon not answering", "busy", "\uE895", "Mac daemon not answering",
                    rev ? "Wait a minute after macOS starts. If it stays, run install-macfs.ps1 again (it installs the Mac daemon)." : install);
                case "offline":
                    if (!macOn) return ("VM off", "neutral", "\uE708", "VM off", "The Mac files come back when macOS starts.");
                    return rev ? ("Connecting", "busy", "\uE895", "Connecting to the Mac", "Waiting for the shared region; restart macOS if this stays.")
                               : ("Not set up", "bad", "", "The VM has no reverse channel", install);
                case "resetting": return ("Connecting", "busy", "\uE895", "Connecting to the Mac", "A new session is starting.");
                case "winfsp_missing": return ("WinFsp missing", "bad", "", "WinFsp missing", "Install WinFsp from winfsp.dev, then press Start.");
                case "mount_failed": return ("Mount failed", "bad", "", "Mount failed",
                    (err.Length > 0 ? err.TrimEnd('.') + ". " : "") + "Pick another drive letter or an empty folder, then Save.");
                case "stopping": return ("Stopping", "busy", "\uE895", "Stopping", null);
                default: return (state.Length > 0 ? state : "Running", "busy", "", "Running", err.Length > 0 ? err : null);
            }
        }
        if (!macOn) return ("VM off", "neutral", "\uE708", "VM off", macEnabled ? "Mac files start by themselves when macOS runs." : "Start macOS, then press Start.");
        if (j.S("start_error") is { Length: > 0 } se) return (se.Contains("mounted") ? "Mount failed" : "Didn't start", "bad", "", "Didn't start", se);
        if (!rev) return ("Not set up", "bad", "", "The VM has no reverse channel", install);
        return ("Stopped", "neutral", "\uE71A", "Stopped", "Press Start to show the Mac in Explorer.");
    }

    void MacParse(string text)
    {
        macFolders.Clear(); macEnabled = true; macMount = "M:"; macHome = true; macDisk = false; macRo = false; macHide = true; macUser = "";
        foreach (var raw in text.Split('\n'))
        {
            var line = raw.TrimEnd('\r', ' '); var probe = line.TrimStart(); if (probe.Length == 0 || probe[0] == '#') continue;
            int eq = line.IndexOf('='); if (eq < 1) continue;
            string k = line[..eq], v = line[(eq + 1)..];
            switch (k)
            {
                case "enabled": macEnabled = v != "0"; break;
                case "mount": if (v.Length > 0) macMount = v; break;
                case "home": macHome = v != "0"; break;
                case "disk": macDisk = v == "1"; break;
                case "read_only": macRo = v == "1"; break;
                case "hide_mac_files": macHide = v != "0"; break;
                case "user": macUser = v; break;
                case "folder":
                    int a = v.IndexOf('|'), b = v.LastIndexOf('|');
                    if (a > 0 && b > a) macFolders.Add(new MacFolder(v[..a], v[(a + 1)..b], v[(b + 1)..] == "ro"));
                    break;
            }
        }
    }
    string MacText()
    {
        var sb = new System.Text.StringBuilder();
        sb.Append("# Mac files in Explorer. Written by WSM Manager (Files); the keys are in docs/mac-in-windows.md.\n");
        sb.Append("enabled=").Append(macEnabled ? 1 : 0).Append('\n');
        sb.Append("mount=").Append(macMount).Append('\n');
        sb.Append("home=").Append(macHome ? 1 : 0).Append('\n');
        sb.Append("disk=").Append(macDisk ? 1 : 0).Append('\n');
        sb.Append("read_only=").Append(macRo ? 1 : 0).Append('\n');
        sb.Append("hide_mac_files=").Append(macHide ? 1 : 0).Append('\n');
        sb.Append("user=").Append(macUser).Append('\n');
        foreach (var f in macFolders) sb.Append("folder=").Append(f.Name).Append('|').Append(f.Path).Append('|').Append(f.Ro ? "ro" : "rw").Append('\n');
        return sb.ToString();
    }
    void MacfsEditable(bool on)
    {
        MountBox.IsEnabled = HomeSwitch.IsEnabled = DiskSwitch.IsEnabled = MacRoSwitch.IsEnabled = HideSwitch.IsEnabled = AutoSwitch.IsEnabled = on;
        MacFolderAdd.IsEnabled = on;
        MacfsSave.IsEnabled = on && macDirty && !macSaving;
        MacfsUndo.IsEnabled = on && macDirty && !macSaving;
    }
    void RenderMacfs()
    {
        rendering = true;
        try
        {
            if (MountBox.Text != macMount) MountBox.Text = macMount;
            HomeSwitch.IsOn = macHome; DiskSwitch.IsOn = macDisk; MacRoSwitch.IsOn = macRo; HideSwitch.IsOn = macHide; AutoSwitch.IsOn = macEnabled;
            RenderMacFolders();
        }
        finally { rendering = false; }
    }
    void RenderMacFolders()
    {
        MacFoldersCard.Items.Clear();
        MacFoldersCard.Description = macFolders.Count == 0 ? "Other folders on the Mac, each with its own name in Explorer."
            : $"{macFolders.Count} more folder{(macFolders.Count == 1 ? "" : "s")}: {string.Join(", ", macFolders.Select(f => f.Name))}";
        foreach (var f in macFolders.ToList())
        {
            var ro = new Button { Content = f.Ro ? "Allow changes" : "Make read only" };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(ro, f.Ro ? $"Allow changes in {f.Name}" : $"Make {f.Name} read only");
            ro.Click += (_, _) =>
            {
                int i = macFolders.FindIndex(x => x.Name == f.Name); if (i < 0) return;
                macFolders[i] = f with { Ro = !f.Ro };
                MacChanged(); RenderMacFolders();
            };
            var rm = new Button { Content = "Remove" };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(rm, $"Remove {f.Name}");
            rm.Click += (_, _) => { macFolders.RemoveAll(x => x.Name == f.Name); MacChanged(); RenderMacFolders(); MacFolderName.Focus(FocusState.Programmatic); };
            MacFoldersCard.Items.Add(new SettingsCard { Header = f.Name, Description = f.Path + (f.Ro ? " · read only" : ""), HeaderIcon = new FontIcon { Glyph = "\uE8B7" },
                Content = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Children = { ro, rm } } });
        }
        if (macFolders.Count == 0) MacFoldersCard.Items.Add(new SettingsCard { Header = "No more folders", Description = "Add one above, for example /Users/Shared." });
    }
    void MacChanged()
    {
        macDirty = true;
        MacfsMessage("Unsaved changes.");
        MacfsEditable(true);
    }
    void MacfsMessage(string t) => MacfsMsg.Text = t;
    void MacFolderMessage(string t) { MacFolderMsg.Text = t; MacFolderMsg.Visibility = t.Length > 0 ? Visibility.Visible : Visibility.Collapsed; }

    void Macfs_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        if (macHome == HomeSwitch.IsOn && macDisk == DiskSwitch.IsOn && macRo == MacRoSwitch.IsOn && macHide == HideSwitch.IsOn && macEnabled == AutoSwitch.IsOn) return;
        macHome = HomeSwitch.IsOn; macDisk = DiskSwitch.IsOn; macRo = MacRoSwitch.IsOn; macHide = HideSwitch.IsOn; macEnabled = AutoSwitch.IsOn;
        MacChanged();
    }
    // TextChanged comes after the change (also after RenderMacfs set the text): only a text that differs from the saved one is an edit.
    void Mount_TextChanged(object s, TextChangedEventArgs e)
    {
        if (rendering || MountBox.Text.Trim() == macMount) return;
        MacChanged();
    }
    // "m" or "m:" -> "M:"; a folder keeps its case, with backslashes and no trailing one. Null when it isn't either.
    static string? MacNormalizeMount(string text)
    {
        var t = text.Trim();
        if (System.Text.RegularExpressions.Regex.IsMatch(t, @"^[A-Za-z]:?$")) { var d = char.ToUpperInvariant(t[0]); return d >= 'D' && d <= 'Z' ? $"{d}:" : null; }
        t = t.Replace('/', '\\').TrimEnd('\\');
        if (!System.Text.RegularExpressions.Regex.IsMatch(t, @"^[A-Za-z]:\\[^\\]")) return null;
        if (t.IndexOfAny(new[] { '*', '?', '"', '<', '>', '|' }) >= 0 || t.IndexOf(':', 2) >= 0 || t.Contains("\\\\")) return null;
        return t;
    }
    void MacFolderAdd_Click(object s, RoutedEventArgs e)
    {
        var name = MacFolderName.Text.Trim();
        var mac = MacFolderPath.Text.Trim();
        if (mac.Length > 1) mac = mac.TrimEnd('/');
        if (mac.Length == 0 || mac[0] != '/')
        { MacFolderMessage("Enter the folder's full Mac path, starting with /, such as /Users/Shared."); MacFolderPath.Focus(FocusState.Programmatic); return; }
        if (name.Length == 0) name = mac == "/" ? "Macintosh HD" : mac.Split('/').Last();
        if (name.Length == 0 || System.Text.Encoding.UTF8.GetByteCount(name) > 63 || name is "." or ".." || name.EndsWith('.')
            || name.IndexOfAny(new[] { '\\', '/', ':', '*', '?', '"', '<', '>', '|' }) >= 0 || name.Any(char.IsControl))
        { MacFolderMessage("Pick a name without these characters: \\ / : * ? \" < > | (and not ending in a dot)."); MacFolderName.Focus(FocusState.Programmatic); return; }
        bool taken = macFolders.Any(x => string.Equals(x.Name, name, StringComparison.OrdinalIgnoreCase))
            || (macHome && string.Equals(name, "Home", StringComparison.OrdinalIgnoreCase))
            || (macDisk && string.Equals(name, "Macintosh HD", StringComparison.OrdinalIgnoreCase));
        if (taken) { MacFolderMessage($"There is already a folder called {name}."); MacFolderName.Focus(FocusState.Programmatic); return; }
        if (macFolders.Count >= 30) { MacFolderMessage("That's the most folders WSM can show (30)."); return; }
        bool ro = (MacFolderMode.SelectedItem as ComboBoxItem)?.Tag as string == "ro";
        macFolders.Add(new MacFolder(name, mac, ro));
        MacFolderName.Text = MacFolderPath.Text = ""; MacFolderMessage("");
        MacChanged(); RenderMacFolders();
    }
    async void MacfsSave_Click(object s, RoutedEventArgs e)
    {
        var mount = MacNormalizeMount(MountBox.Text);
        if (mount == null) { MacfsMessage("Enter a drive letter from D: to Z:, or the full path of an empty folder such as C:\\Mac."); MountBox.Focus(FocusState.Programmatic); return; }
        macMount = mount;
        macSaving = true; MacfsEditable(true); MacfsMessage("Saving…");
        var r = await Api.Post("/api/macfs/config", MacText());
        macSaving = false;
        if (r.Ok)
        {
            macDirty = false; macLoaded = r.Json.S("config") ?? macLoaded;
            MacfsMessage(macRunning ? "Saved. Explorer shows the change within a second or two." : "Saved.");
            Ui.Toast("Mac files settings saved.", InfoBarSeverity.Success);
            RenderMacfs();
        }
        else MacfsMessage(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't save the Mac files settings.");
        MacfsEditable(true);
        await RefreshMacfs();
    }
    async void MacfsUndo_Click(object s, RoutedEventArgs e)
    {
        macDirty = false; macLoaded = "\0"; MacfsMessage(""); MacFolderMessage("");
        await RefreshMacfs();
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
        macAction = true;
        if (action == "start") { MacfsBadge.Set("Starting", "busy", "\uE895"); MacfsCard.Header = "Starting"; }
        else if (action == "stop") { MacfsBadge.Set("Stopping", "busy", "\uE895"); MacfsCard.Header = "Stopping"; }
        try { await MacTools.Files(action); }
        finally { macAction = false; }
        await RefreshMacfs();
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
