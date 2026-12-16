using System.Text.Json.Nodes;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Windows.System;
namespace WsmManager;

public static class SystemApps
{
    public static readonly (string Id, string Name, string Path)[] List =
    {
        ("com.apple.finder", "Finder", "/System/Library/CoreServices/Finder.app"),
        ("com.apple.systempreferences", "System Settings", "/System/Applications/System Settings.app"),
        ("com.apple.Console", "Console", "/System/Applications/Utilities/Console.app"),
        ("com.apple.DiskUtility", "Disk Utility", "/System/Applications/Utilities/Disk Utility.app"),
        ("com.apple.MobileSMS", "Messages", "/System/Applications/Messages.app"),
        ("com.apple.FaceTime", "FaceTime", "/System/Applications/FaceTime.app"),
        ("com.apple.Terminal", "Terminal", "/System/Applications/Utilities/Terminal.app"),
        ("com.apple.ActivityMonitor", "Activity Monitor", "/System/Applications/Utilities/Activity Monitor.app"),
        ("com.apple.calculator", "Calculator", "/System/Applications/Calculator.app"),
        ("com.apple.iCal", "Calendar", "/System/Applications/Calendar.app"),
        ("com.apple.Notes", "Notes", "/System/Applications/Notes.app"),
        ("com.apple.reminders", "Reminders", "/System/Applications/Reminders.app"),
        ("com.apple.Preview", "Preview", "/System/Applications/Preview.app"),
        ("com.apple.Photos", "Photos", "/System/Applications/Photos.app"),
        ("com.apple.Music", "Music", "/System/Applications/Music.app"),
        ("com.apple.mail", "Mail", "/System/Applications/Mail.app"),
        ("com.apple.Maps", "Maps", "/System/Applications/Maps.app"),
        ("com.apple.weather", "Weather", "/System/Applications/Weather.app"),
        ("com.apple.clock", "Clock", "/System/Applications/Clock.app"),
        ("com.apple.AddressBook", "Contacts", "/System/Applications/Contacts.app"),
        ("com.apple.QuickTimePlayerX", "QuickTime Player", "/System/Applications/QuickTime Player.app"),
        ("com.apple.shortcuts", "Shortcuts", "/System/Applications/Shortcuts.app"),
        ("com.apple.freeform", "Freeform", "/System/Applications/Freeform.app"),
        ("com.apple.Stickies", "Stickies", "/System/Applications/Stickies.app"),
        ("com.apple.FontBook", "Font Book", "/System/Applications/Font Book.app"),
        ("com.apple.ScriptEditor2", "Script Editor", "/System/Applications/Utilities/Script Editor.app"),
        ("com.apple.SystemProfiler", "System Information", "/System/Applications/Utilities/System Information.app"),
        ("com.apple.screenshot.launcher", "Screenshot", "/System/Applications/Utilities/Screenshot.app"),
        ("com.apple.Automator", "Automator", "/System/Applications/Automator.app"),
        ("com.apple.podcasts", "Podcasts", "/System/Applications/Podcasts.app"),
        ("com.apple.TV", "TV", "/System/Applications/TV.app"),
        ("com.apple.iBooksX", "Books", "/System/Applications/Books.app"),
        ("com.apple.Passwords", "Passwords", "/System/Applications/Passwords.app"),
        ("com.apple.PhotoBooth", "Photo Booth", "/System/Applications/Photo Booth.app"),
        ("com.apple.VoiceMemos", "Voice Memos", "/System/Applications/VoiceMemos.app"),
        ("com.apple.stocks", "Stocks", "/System/Applications/Stocks.app"),
        ("com.apple.Chess", "Chess", "/System/Applications/Chess.app"),
        ("com.apple.Dictionary", "Dictionary", "/System/Applications/Dictionary.app"),
    };
    public static readonly HashSet<string> Ids = List.Select(a => a.Id).ToHashSet();
    // Offered on the shelf until they are in the library ("Add from macOS").
    public static readonly (string Id, string Name, string Path, string Asset)[] Builtin =
    {
        ("com.apple.Safari", "Safari", "/Applications/Safari.app", "ms-appx:///Assets/safari.svg"),
        ("com.apple.AppStore", "App Store", "/System/Applications/App Store.app", "ms-appx:///Assets/appstore.svg"),
    };
}

// Opening, installing and removing Mac apps. Installs can also start from File Explorer, so the job is always watched.
public static class AppActions
{
    public static readonly HashSet<string> Opening = new();
    public static readonly HashSet<string> JustInstalled = new();
    public static JsonNode? Install;          // the running install job (GET /api/apps/install/status), null when none
    public static event Action? Changed;
    static long lastJobSeen;
    static bool watching;

    // Opening an app works whatever state WSM and macOS are in: the launch waits for wsmd (Api.BeforeAction), wsmd boots
    // macOS for it (POST /api/apps/launch starts the runtime), and the tile says "Starting macOS…" meanwhile.
    public static async Task Open(string id, string name)
    {
        if (!Opening.Add(id)) return;
        Lifecycle.NoteStarting();
        Changed?.Invoke();
        var r = await Api.Post("/api/apps/launch", id, Api.Slow);
        if (r.Offline && !Lifecycle.ServiceUp) { Opening.Remove(id); Changed?.Invoke(); return; }   // WSM didn't start: the banner says why
        if (!r.Offline && !r.Ok) Ui.Toast(r.Error ?? $"{name} couldn't open.", InfoBarSeverity.Error);
        else if (r.Json.S("hint") is { Length: > 0 } hint) Ui.Toast(hint);
        // "Opening" until its window appears: while macOS starts (up to 5 minutes), then 45 s. 20 s after macOS is
        // ready, ask it why instead of waiting in silence.
        var t0 = DateTime.UtcNow; DateTime? ready = null; var asked = false;
        while (r.Ok || r.Offline)
        {
            var now = DateTime.UtcNow;
            if (Wsm.Running.Contains(name)) break;
            var phase = Lifecycle.Mac.Phase;
            if (phase is MacPhase.NeedsAttention or MacPhase.NotInstalled || !Lifecycle.ServiceUp && Lifecycle.Service.Phase == ServicePhase.Failed) break;
            if (phase == MacPhase.Ready) ready ??= now;
            if (ready == null ? (now - t0).TotalMinutes > 5 : (now - ready.Value).TotalSeconds > 45) break;
            if (!asked && ready != null && (now - ready.Value).TotalSeconds > 20)
            {
                asked = true;
                var c = await Api.Post("/api/apps/check", id, Api.Slow);
                if (Wsm.Running.Contains(name)) break;
                if (c.Ok && c.Json.S("reason") is { } reason && reason != "running" && reason.Length > 0)
                { Ui.Toast(c.Json.S("message") is { Length: > 0 } m ? m : $"{name} didn't open.", InfoBarSeverity.Error); break; }
                if (c.Ok && c.Json.S("message") is { Length: > 0 } m2) Ui.Toast(m2);
            }
            await Task.Delay(400);
        }
        Opening.Remove(id);
        Changed?.Invoke();
    }

    public static async Task PickAndInstall()
    {
        // wsmd shows the Open dialog itself and answers when it closes.
        var pick = await Api.Post("/api/dialog/pick-app", "", Api.Dialog);
        if (pick.Offline) { Lifecycle.Nudge(); return; }
        if (!pick.Ok || pick.Json.S("path") is not { Length: > 0 } path) return;
        await InstallFile(path);
    }

    public static async Task InstallFile(string path)
    {
        var name = Path.GetFileName(path);
        var r = await Api.Post("/api/apps/install", path);
        if (r.Offline) { Lifecycle.Nudge(); return; }
        if (!r.Ok) { Ui.Toast(r.Error ?? $"Couldn't install {name}.", InfoBarSeverity.Error); return; }
        Install = new JsonObject { ["running"] = true, ["job"] = r.Json.D("job"), ["percent"] = 2, ["stage"] = "Getting ready", ["file"] = name };
        Changed?.Invoke();
    }

    public static async Task AddBuiltin(string name, string path)
    {
        if (Install.B("running")) { Ui.Toast("Another app is being added. One moment."); return; }
        var r = await Api.Post("/api/apps/add-builtin", path);
        if (r.Offline) { Lifecycle.Nudge(); return; }
        if (!r.Ok) { Ui.Toast(r.Error ?? $"Couldn't add {name}.", InfoBarSeverity.Error); return; }
        Install = new JsonObject { ["running"] = true, ["job"] = r.Json.D("job"), ["percent"] = 5, ["stage"] = "Getting ready", ["file"] = path.Split('/').Last() };
        Changed?.Invoke();
    }

    public static async Task Remove(string id, string name)
    {
        if (!await Ui.Confirm($"Uninstall {name}?", "The app is removed from macOS and from Start. Its documents in your Windows folders are not touched.", "Uninstall", destructive: true)) return;
        var r = await Api.Post("/api/apps/remove", id);
        if (r.Offline) { Lifecycle.Nudge(); return; }
        Ui.Toast(r.Ok ? $"Uninstalled {name}." : $"Couldn't uninstall {name}.", r.Ok ? InfoBarSeverity.Informational : InfoBarSeverity.Error);
        await Wsm.RefreshAppsAsync();
    }

    // Polls the install job: every 0.5 s while one runs, otherwise every 2 s.
    public static async void Watch()
    {
        if (watching) return;
        watching = true;
        while (true)
        {
            var s = (await Api.Get("/api/apps/install/status")).Json;
            if (s != null && s.D("job") > 0)
            {
                var job = (long)s.D("job");
                var wasRunning = Install.B("running");
                if (s.B("running")) { Install = s; Changed?.Invoke(); }
                else if (s.B("done") && job != lastJobSeen && (wasRunning || lastJobSeen != 0))
                {
                    Install = null;
                    var apps = s.A("apps").Items().ToList();
                    if (s.B("ok"))
                    {
                        foreach (var a in apps) JustInstalled.Add(a.S("id") ?? "");
                        var names = string.Join(", ", apps.Select(a => a.S("name")));
                        if (s.Bn("opens") == false) Ui.Toast($"{names} was added to your apps.", InfoBarSeverity.Success);   // an App Store download
                        else Ui.Toast($"{names} is installed and opening.", InfoBarSeverity.Success);
                    }
                    else Ui.Toast(s.S("error") is { Length: > 0 } e ? e : "Couldn't install the app.", InfoBarSeverity.Error);
                    Changed?.Invoke();
                    await Wsm.RefreshAppsAsync();
                }
                if (s.B("done")) lastJobSeen = job;
            }
            else if (s != null && lastJobSeen == 0) lastJobSeen = -1;
            await Task.Delay(Install.B("running") ? 500 : 2000);
        }
    }
}

public static class Diagnostics
{
    public static async Task SaveLogs()
    {
        var r = await Api.Post("/api/diagnostics/export", "", Api.Slow);
        Ui.Toast(r.Ok ? $"Report saved to {r.Json.S("path")}" : "Couldn't save the report.", r.Ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    public static async Task FreeUpSpace()
    {
        var r = await Api.Post("/api/vm/compact");
        Ui.Toast(r.Ok ? "WSM will free up space the next time no Mac app is open for a few minutes." : r.Error ?? "Couldn't schedule that. Try again.",
                 r.Ok ? InfoBarSeverity.Success : InfoBarSeverity.Error);
    }

    // Versions, runtime state and hardware. No paths or user names.
    public static async Task<string> BugReportText()
    {
        var upd = (await Api.Get("/api/update/status")).Json; var idle = (await Api.Get("/api/settings/idle-shutdown")).Json;
        await Wsm.RefreshHostAsync(); await Desk.RefreshAsync();
        var vm = Wsm.Vm; var h = Wsm.Host; var d = Desk.State;
        var os = $"Windows {Environment.OSVersion.Version}";
        string desk = Desk.Available == false ? "not in this build" : d.B("active") ? $"open ({d.S("scale")}, {Fmt.Res(d.S("source"))})" : "closed";
        var lines = new[]
        {
            $"WSM {upd.S("current") ?? "unknown"}{(upd.B("available") ? $" (update {upd.S("latest")} available)" : "")}",
            $"{os}; {h.S("cpu_name") ?? "CPU unknown"}; {(h.I("logical_cpus") > 0 ? h.I("logical_cpus").ToString() : "?")} logical cores; {(h.D("total_ram_mb") > 0 ? Fmt.Gb(h.D("total_ram_mb")) : "?")} RAM",
            $"Runtime: {Wsm.Runtime}; {(vm.I("vcpus") > 0 ? vm.I("vcpus").ToString() : "?")} cores, {(vm.D("ram_mb") > 0 ? Fmt.Gb(vm.D("ram_mb")) : "?")} allocated, {(vm.D("working_set_mb") > 0 ? Fmt.Gb(vm.D("working_set_mb")) : "?")} in use; up {(vm.D("uptime_ms") > 0 ? Fmt.Uptime(vm.D("uptime_ms")) : "n/a")}",
            $"GPU: {(vm.S("compositor_gpu") is { Length: > 0 } g ? g : h.S("gpu") ?? "unknown")}",
            $"Open apps: {Wsm.Running.Count}; idle shutdown: {(idle.B("enabled") ? "on" : "off")}",
            $"Desktop mode: {desk}{(d.S("hotkey") is { Length: > 0 } hk ? $"; hotkey {hk}" : "")}",
            $"Setup: {Wsm.Setup.S("state") ?? "n/a"}{(vm.S("last_error") is { Length: > 0 } le ? $"; last error: {le}" : "")}",
            "Manager: WinUI",
        };
        return string.Join("\n", lines);
    }
    public static async Task CopyBugReport() => Ui.Copy(await BugReportText(), "Bug report details copied.");
    public const string MacFilesPath = "%USERPROFILE%\\WSM-Mac";
}

// Update check and install (GET /api/update/status, POST /api/update/check, /api/update/install).
public static class Updates
{
    // With an update available: confirm and install it. Otherwise: start a check.
    public static async Task Run(System.Text.Json.Nodes.JsonNode? status = null)
    {
        status ??= (await Api.Get("/api/update/status")).Json;
        if (status.B("available"))
        {
            var latest = status.S("latest");
            if (!await Ui.Confirm($"Install WSM {latest} now?", "macOS shuts down and WSM closes during the update. Save your work in Mac apps first.", "Install update")) return;
            var r = await Api.Post("/api/update/install", "", Api.Slow);
            if (!r.Ok) Ui.Fail(r, r.Error ?? "The update couldn't be started.");
            else Ui.Toast("Installing the update. WSM opens again when it's done.");
            return;
        }
        var c = await Api.Post("/api/update/check");
        if (c.Offline) Lifecycle.Nudge();
    }
}

// Ctrl+K: search apps, pages and actions.
public static class Palette
{
    sealed record Item(string Label, string Hint, Func<Task> Run);
    static bool open;

    static List<Item> Source()
    {
        var main = App.Main!;
        var items = new List<Item>();
        // The six pages, then each former page by its old name as a section ("Go to Mac › Snapshots").
        foreach (var p in MainWindow.PageList) items.Add(new($"Go to {p.Title}", "Page", () => { main.Navigate(p.Tag); return Task.CompletedTask; }));
        foreach (var m in NavMap.Moved)
        {
            if (MainWindow.PageList.Any(p => p.Title == m.OldTitle)) continue;            // "Apps" is the page itself
            var to = $"{m.Tag}/{m.Section}";
            items.Add(new($"Go to {NavMap.Title(m.Tag)} › {m.OldTitle}", "Page", () => { main.Navigate(to); return Task.CompletedTask; }));
        }
        foreach (var a in NavMap.Added)
        {
            var to = $"{a.Tag}/{a.Section}";
            items.Add(new($"Go to {NavMap.Title(a.Tag)} › {a.Label}", "Page", () => { main.Navigate(to); return Task.CompletedTask; }));
        }
        items.Add(new(Desk.Active ? "Back to app windows" : "Open Mac desktop", "Action", Desk.ToggleAsync));
        items.Add(new("Start or show macOS full session", "Action", async () =>
        {
            main.Navigate("Mac/desktop");
            if (main.Section<Sections.DesktopSection>() is { } d) await d.StartOrShowSessionAsync();
        }));
        items.Add(new("Install app", "Action", AppActions.PickAndInstall));
        items.Add(new(Wsm.IsAwake ? "Sleep macOS" : "Wake macOS", "Action", Wsm.ToggleSleepAsync));
        items.Add(new("Shut down macOS", "Action", Wsm.ShutDownAsync));
        items.Add(new("Check for updates", "Action", async () => { await Updates.Run(); main.Navigate("Settings/general"); }));
        items.Add(new("Test network connection", "Action", () => { main.Navigate("FilesNetwork/network"); main.Section<Sections.NetworkSection>()?.RunTest(); return Task.CompletedTask; }));
        items.Add(new("Add a port forward", "Action", () => { main.Navigate("FilesNetwork/network"); main.Section<Sections.NetworkSection>()?.FocusNewForward(); return Task.CompletedTask; }));
        items.Add(new("Copy SSH command", "Action", () => { Ui.Copy("ssh wsm", "Command copied."); return Task.CompletedTask; }));
        items.Add(new("Copy bug report details", "Action", Diagnostics.CopyBugReport));
        items.Add(new("Save logs", "Action", Diagnostics.SaveLogs));
        items.Add(new("Free up space", "Action", Diagnostics.FreeUpSpace));
        items.Add(new("Open Mac files folder", "Action", () => MacTools.Files("open")));
        items.Add(new("Start Mac file provider", "Action", async () => { await MacTools.Files("start"); main.Navigate("FilesNetwork/files"); }));
        items.Add(new("Stop Mac file provider", "Action", async () => { await MacTools.Files("stop"); main.Navigate("FilesNetwork/files"); }));
        items.Add(new("Open Windows Terminal (ssh wsm)", "Action", MacTools.OpenTerminal));
        items.Add(new("Check developer tools", "Action", async () => { await MacTools.CheckDevTools(); main.Navigate("Apps/developer"); }));
        items.Add(new("Copy Mac Files path", "Action", async () =>
        {
            // The live path when wsmd knows it (GET /api/files/status), else the default folder.
            var path = (await Api.Get("/api/files/status")).Json.S("path");
            Ui.Copy(string.IsNullOrEmpty(path) ? Diagnostics.MacFilesPath : path, "Path copied.");
        }));
        foreach (var a in Wsm.Apps)
        {
            string id = a.S("id") ?? "", name = a.S("name") ?? id;
            items.Add(new($"Open {name}", "App", () => AppActions.Open(id, name)));
        }
        return items;
    }

    public static async Task ShowAsync()
    {
        if (open) return;
        open = true;
        try
        {
            var all = Source();
            var box = new TextBox { PlaceholderText = "Search apps, pages and actions", MinWidth = 440 };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(box, "Search apps, pages and actions");
            var list = new ListView { SelectionMode = ListViewSelectionMode.Single, IsItemClickEnabled = true, Height = 340, Margin = new Thickness(0, 8, 0, 0) };
            var none = new TextBlock { Text = "Nothing matches.", Margin = new Thickness(12, 12, 0, 0), Visibility = Visibility.Collapsed, Style = (Style)Application.Current.Resources["Note"] };
            var foot = new TextBlock { Text = "Up and Down move · Enter runs · Esc closes", Margin = new Thickness(0, 8, 0, 0), Style = (Style)Application.Current.Resources["Note"] };
            var panel = new StackPanel(); panel.Children.Add(box); panel.Children.Add(list); panel.Children.Add(none); panel.Children.Add(foot);
            var d = new ContentDialog { Content = panel, CloseButtonText = "Close", DefaultButton = ContentDialogButton.None };
            Item? chosen = null;

            void Render()
            {
                var terms = box.Text.Trim().ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries);
                list.Items.Clear();
                foreach (var it in all.Where(i => terms.All(t => i.Label.ToLowerInvariant().Contains(t))).Take(40))
                {
                    var g = new Grid { Tag = it };
                    g.Children.Add(new TextBlock { Text = it.Label });
                    g.Children.Add(new TextBlock { Text = it.Hint, HorizontalAlignment = HorizontalAlignment.Right, Style = (Style)Application.Current.Resources["Note"] });
                    list.Items.Add(new ListViewItem { Content = g, Tag = it });
                }
                none.Visibility = list.Items.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
                if (list.Items.Count > 0) list.SelectedIndex = 0;
            }
            void Choose(object? o) { if (o is FrameworkElement { Tag: Item it }) { chosen = it; d.Hide(); } }
            box.TextChanged += (_, _) => Render();
            box.KeyDown += (_, e) =>
            {
                if (e.Key == VirtualKey.Down && list.Items.Count > 0) { list.SelectedIndex = Math.Min(list.SelectedIndex + 1, list.Items.Count - 1); list.ScrollIntoView(list.SelectedItem); e.Handled = true; }
                else if (e.Key == VirtualKey.Up && list.Items.Count > 0) { list.SelectedIndex = Math.Max(list.SelectedIndex - 1, 0); list.ScrollIntoView(list.SelectedItem); e.Handled = true; }
                else if (e.Key == VirtualKey.Enter) { Choose(list.SelectedItem); e.Handled = true; }
            };
            list.ItemClick += (_, e) => Choose(e.ClickedItem);
            d.Opened += (_, _) => box.Focus(FocusState.Programmatic);
            Render();
            await Ui.ShowDialog(d);
            if (chosen != null) await chosen.Run();
        }
        finally { open = false; }
    }
}
