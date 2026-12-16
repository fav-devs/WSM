using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using Windows.ApplicationModel.DataTransfer;
using Windows.Storage;
namespace WsmManager.Sections;

// Now the Apps section (tab) of the Apps page (Pages/AppsPage.xaml.cs): the shelf of Mac apps, installing (button and
// drag and drop) and the Updates menu (LibrarySection.Updates.cs).
public enum TileKind { App, Installing, Builtin, SystemFolder, Add }

// One shelf tile. Updated in place so tiles don't flicker when only their state changes.
public sealed class Tile : INotifyPropertyChanged
{
    public event PropertyChangedEventHandler? PropertyChanged;
    public string Key = "", Id = "", PathInMac = "";
    public TileKind Kind;
    public bool Builtin;                     // an app that ships with macOS and isn't in the library yet
    public DateTime IconRetryAt = DateTime.MaxValue;
    string name = "", note = "", label = "", initial = "", glyph = "";
    string? tip;
    ImageSource? icon, mini0, mini1, mini2, mini3;
    bool iconOk = true, running, folder, update;
    double progress = -1;

    void Set<T>(ref T field, T value, [CallerMemberName] string? p = null, params string[] also)
    {
        if (EqualityComparer<T>.Default.Equals(field, value)) return;
        field = value;
        PropertyChanged?.Invoke(this, new(p));
        foreach (var a in also) PropertyChanged?.Invoke(this, new(a));
    }
    public string Name { get => name; set => Set(ref name, value); }
    public string Note { get => note; set => Set(ref note, value); }
    public string Label { get => label; set => Set(ref label, value); }
    public string? Tip { get => tip; set => Set(ref tip, value); }
    public string Initial { get => initial; set => Set(ref initial, value); }
    public string Glyph { get => glyph; set => Set(ref glyph, value, null, nameof(IconVisible), nameof(FallbackVisible)); }
    public ImageSource? Icon { get => icon; set => Set(ref icon, value, null, nameof(IconVisible), nameof(FallbackVisible)); }
    public bool IconOk { get => iconOk; set => Set(ref iconOk, value, null, nameof(IconVisible), nameof(FallbackVisible)); }
    public bool Folder { get => folder; set => Set(ref folder, value, null, nameof(FolderVisible), nameof(IconVisible), nameof(FallbackVisible)); }
    public bool Running { get => running; set => Set(ref running, value, null, nameof(RunningVisible)); }
    public bool Update { get => update; set => Set(ref update, value, null, nameof(UpdateVisible)); }   // a newer version is available
    public double Progress { get => progress; set => Set(ref progress, value, null, nameof(ProgressVisible)); }
    public ImageSource? Mini0 { get => mini0; set => Set(ref mini0, value); }
    public ImageSource? Mini1 { get => mini1; set => Set(ref mini1, value); }
    public ImageSource? Mini2 { get => mini2; set => Set(ref mini2, value); }
    public ImageSource? Mini3 { get => mini3; set => Set(ref mini3, value); }
    public Visibility IconVisible => !folder && icon != null && iconOk && glyph.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
    public Visibility FallbackVisible => !folder && (icon == null || !iconOk || glyph.Length > 0) ? Visibility.Visible : Visibility.Collapsed;
    public Visibility FolderVisible => folder ? Visibility.Visible : Visibility.Collapsed;
    public Visibility RunningVisible => running ? Visibility.Visible : Visibility.Collapsed;
    public Visibility UpdateVisible => update ? Visibility.Visible : Visibility.Collapsed;
    public Visibility ProgressVisible => progress >= 0 ? Visibility.Visible : Visibility.Collapsed;
}

public sealed partial class LibrarySection : UserControl, ISection
{
    readonly ObservableCollection<Tile> tiles = new();
    readonly ObservableCollection<Tile> systemTiles = new();
    int IconPx => (int)Math.Min(256, Math.Ceiling(64 * (XamlRoot?.RasterizationScale ?? 1)));

    public LibrarySection()
    {
        InitializeComponent();
        Shelf.ItemsSource = tiles;
    }
    public void Shown()
    {
        Wsm.Changed += Render; Wsm.AppsChanged += Render; AppActions.Changed += Render; Desk.Changed += Render; Lifecycle.Changed += Render;
        AppActions.Watch();
        StartLibrary();
        RenderLibrary();
    }
    public void Hidden()
    {
        Wsm.Changed -= Render; Wsm.AppsChanged -= Render; AppActions.Changed -= Render; Desk.Changed -= Render; Lifecycle.Changed -= Render;
        StopLibrary();
    }

    ImageSource IconFor(Tile t, string id, string extra = "")
    {
        var b = new BitmapImage(new Uri(Api.IconUrl(id, IconPx, extra))) { DecodePixelWidth = IconPx, DecodePixelType = DecodePixelType.Physical };
        b.ImageOpened += (_, _) => { t.IconOk = true; t.IconRetryAt = DateTime.MaxValue; };
        b.ImageFailed += (_, _) => { t.IconOk = false; t.IconRetryAt = DateTime.UtcNow.AddSeconds(30); };
        return b;
    }

    void Render()
    {
        // WSM's and macOS's state is the header chip's (and the banner's) alone. Here: how many apps are open, and the
        // one thing the chip can't do, setting macOS up.
        var mac = Lifecycle.Mac.Phase;
        var open = mac == MacPhase.Ready ? Wsm.Running.Count : 0;
        StatusBadge.Set($"{open} open", "good");
        StatusBadge.Visibility = open > 0 ? Visibility.Visible : Visibility.Collapsed;
        StatusAction.Content = "Set up macOS";
        StatusAction.Visibility = mac == MacPhase.NotInstalled ? Visibility.Visible : Visibility.Collapsed;
        StatusRow.Visibility = open > 0 || mac == MacPhase.NotInstalled ? Visibility.Visible : Visibility.Collapsed;
        var deskOff = Desk.Available == false;
        // Off or asleep: the button starts macOS and then opens the desktop (Desk.OpenAsync), saying so while it waits.
        DesktopButtonText.Text = Desk.StartingMac ? LifeView.OpeningNote(Lifecycle.Service, Lifecycle.Mac) : Desk.Active ? "Back to app windows" : "Open Mac desktop";
        DesktopButtonRing.IsActive = Desk.StartingMac;
        DesktopButtonRing.Visibility = Desk.StartingMac ? Visibility.Visible : Visibility.Collapsed;
        DesktopButtonIcon.Visibility = Desk.StartingMac ? Visibility.Collapsed : Visibility.Visible;
        DesktopButton.IsEnabled = !deskOff && !Wsm.Blocked && !Desk.StartingMac;

        var library = Wsm.Apps.Where(x => !SystemApps.Ids.Contains(x.S("id") ?? "")).ToList();
        var install = AppActions.Install;
        var installing = install.B("running");
        // "No apps yet" only from wsmd itself: until it answers, the list is the cached one (or not known yet).
        Empty.Visibility = library.Count == 0 && !installing && Lifecycle.ServiceUp && !Wsm.AppsFromCache ? Visibility.Visible : Visibility.Collapsed;

        var want = new List<Tile>();
        foreach (var app in library)
        {
            string id = app.S("id") ?? "", name = app.S("name") ?? id;
            var t = Find(tiles, "app:" + id) ?? new Tile { Key = "app:" + id, Kind = TileKind.App, Id = id, Initial = name.Trim().FirstOrDefault().ToString().ToUpperInvariant() };
            t.Name = name;
            Sync(t, app);
            want.Add(t);
        }
        if (installing)
        {
            var t = Find(tiles, "installing") ?? new Tile { Key = "installing", Kind = TileKind.Installing, Glyph = "\uE8E5" };
            var file = install.S("file") ?? "App";
            var nm = System.Text.RegularExpressions.Regex.Replace(file, @"\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$", "", System.Text.RegularExpressions.RegexOptions.IgnoreCase);
            t.Name = nm; t.Progress = Math.Round(install.D("percent")); t.Note = install.S("stage") is { Length: > 0 } st ? st : "Installing";
            t.Label = $"Installing {nm}, {t.Progress}%";
            want.Add(t);
        }
        foreach (var b in SystemApps.Builtin)
        {
            if (Wsm.Apps.Any(x => x.S("id") == b.Id) || (installing && install.S("file") == b.Path.Split('/').Last())) continue;
            var t = Find(tiles, "builtin:" + b.Id) ?? new Tile { Key = "builtin:" + b.Id, Kind = TileKind.Builtin, Id = b.Id, PathInMac = b.Path, Name = b.Name,
                Note = "Add from macOS", Label = $"Add {b.Name} from macOS", Tip = $"Add {b.Name} to your apps", Icon = new SvgImageSource(new Uri(b.Asset)) };
            want.Add(t);
        }
        var folder = Find(tiles, "system") ?? new Tile { Key = "system", Kind = TileKind.SystemFolder, Name = "System Apps", Note = $"{SystemApps.List.Length} apps",
            Label = $"System Apps, {SystemApps.List.Length} apps", Folder = true };
        if (folder.Mini0 == null)
        {
            var minis = SystemApps.List.Take(4).Select(x => (ImageSource)new BitmapImage(new Uri(Api.IconUrl(x.Id, IconPx / 2))) { DecodePixelWidth = IconPx / 2 }).ToArray();
            folder.Mini0 = minis[0]; folder.Mini1 = minis[1]; folder.Mini2 = minis[2]; folder.Mini3 = minis[3];
        }
        want.Add(folder);
        want.Add(Find(tiles, "add") ?? new Tile { Key = "add", Kind = TileKind.Add, Name = "Install app", Note = "or drop a file", Label = "Install app", Glyph = "\uE710" });

        // Keyed reconcile: remove what's gone, then put each wanted tile at its index.
        for (int i = tiles.Count - 1; i >= 0; --i) if (!want.Contains(tiles[i])) tiles.RemoveAt(i);
        for (int i = 0; i < want.Count; ++i)
        {
            int at = tiles.IndexOf(want[i]);
            if (at < 0) tiles.Insert(i, want[i]); else if (at != i) tiles.Move(at, i);
        }
        RenderSystemApps();
    }

    static Tile? Find(IEnumerable<Tile> list, string key) => list.FirstOrDefault(t => t.Key == key);

    void Sync(Tile t, System.Text.Json.Nodes.JsonNode? app)
    {
        if (t.Icon == null || (!t.IconOk && DateTime.UtcNow >= t.IconRetryAt))
        {
            t.IconRetryAt = DateTime.UtcNow.AddSeconds(30);
            t.Icon = IconFor(t, t.Id, t.Icon == null ? "" : $"&t={DateTime.UtcNow.Ticks}");
        }
        var busy = AppActions.Opening.Contains(t.Id);
        var running = Wsm.Running.Contains(t.Name);
        t.Running = running && !busy;
        t.Note = busy ? LifeView.OpeningNote(Lifecycle.Service, Lifecycle.Mac) : running ? "Open" : t.Builtin ? "Add from macOS" : app.B("requires_arm64_translation") ? "Apple silicon only" : app.S("version") ?? "";
        t.Label = t.Name + (busy ? ", " + LifeView.OpeningNote(Lifecycle.Service, Lifecycle.Mac).TrimEnd('…').ToLowerInvariant() : running ? ", open" : "");
        t.Tip = $"{t.Name} {app.S("version")}".Trim();
        if (!t.Builtin) SyncUpdate(t);
        if (AppActions.JustInstalled.Remove(t.Id)) t.Note = "Just installed";
    }

    void RenderSystemApps()
    {
        foreach (var (id, name, path) in SystemApps.List)
        {
            var registered = Wsm.Apps.FirstOrDefault(x => x.S("id") == id);
            var key = (registered != null ? "sysreg:" : "sys:") + id;
            var t = Find(systemTiles, key);
            if (t == null)
            {
                var old = Find(systemTiles, (registered != null ? "sys:" : "sysreg:") + id);   // replace the shortcut once its launch entry arrives
                t = new Tile { Key = key, Kind = TileKind.App, Id = id, PathInMac = path, Name = name, Builtin = registered == null, Initial = name[..1] };
                if (old != null) systemTiles[systemTiles.IndexOf(old)] = t; else systemTiles.Add(t);
            }
            Sync(t, registered);
        }
    }

    // ---------- actions ----------
    async void Shelf_ItemClick(object s, ItemClickEventArgs e)
    {
        if (e.ClickedItem is not Tile t) return;
        switch (t.Kind)
        {
            case TileKind.App: if (t.Builtin) await AppActions.AddBuiltin(t.Name, t.PathInMac); else await AppActions.Open(t.Id, t.Name); break;
            case TileKind.Builtin: await AppActions.AddBuiltin(t.Name, t.PathInMac); break;
            case TileKind.SystemFolder: await ShowSystemApps(); break;
            case TileKind.Add: await AppActions.PickAndInstall(); break;
        }
    }

    async Task ShowSystemApps()
    {
        var grid = new GridView { ItemsSource = systemTiles, ItemTemplate = (DataTemplate)Resources["TileTemplate"], SelectionMode = ListViewSelectionMode.None, IsItemClickEnabled = true, MaxHeight = 460 };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(grid, "System applications");
        var d = new ContentDialog { Title = "System Apps", Content = grid, CloseButtonText = "Close" };
        d.Resources["ContentDialogMaxWidth"] = 720.0;
        Tile? chosen = null;
        grid.ItemClick += (_, e) => { chosen = e.ClickedItem as Tile; d.Hide(); };
        await Ui.ShowDialog(d);
        if (chosen == null) return;
        if (chosen.Builtin) await AppActions.AddBuiltin(chosen.Name, chosen.PathInMac); else await AppActions.Open(chosen.Id, chosen.Name);
    }

    void Shelf_ContextRequested(UIElement s, Microsoft.UI.Xaml.Input.ContextRequestedEventArgs e)
    {
        var t = (e.OriginalSource as FrameworkElement)?.DataContext as Tile ?? (e.OriginalSource as GridViewItem)?.Content as Tile;
        if (t is not { Kind: TileKind.App, Builtin: false }) return;
        var menu = new MenuFlyout();
        var open = new MenuFlyoutItem { Text = "Open", Icon = new FontIcon { Glyph = "\uE8A7" } };
        open.Click += async (_, _) => await AppActions.Open(t.Id, t.Name);
        var remove = new MenuFlyoutItem { Text = "Uninstall", Icon = new FontIcon { Glyph = "\uE74D" } };
        remove.Click += async (_, _) => await AppActions.Remove(t.Id, t.Name);
        menu.Items.Add(open); menu.Items.Add(remove);
        AddLibraryItems(menu, t);
        var target = (FrameworkElement)e.OriginalSource;
        if (e.TryGetPosition(target, out var pt)) menu.ShowAt(target, pt); else menu.ShowAt(target);
        e.Handled = true;
    }

    async void Install_Click(object s, RoutedEventArgs e) => await AppActions.PickAndInstall();
    async void Desktop_Click(object s, RoutedEventArgs e) { DesktopButton.IsEnabled = false; await Desk.ToggleAsync(); Render(); }
    void StatusAction_Click(object s, RoutedEventArgs e) => App.Main!.ShowSetup();

    // ---------- drop a Mac app anywhere on the section to install it ----------
    // Handled: MainWindow's PageFrame drop handler (every other page and section) must not install the file again.
    void Page_DragOver(object s, DragEventArgs e)
    {
        if (!e.DataView.Contains(StandardDataFormats.StorageItems)) return;
        e.Handled = true;
        e.AcceptedOperation = DataPackageOperation.Copy;
        e.DragUIOverride.Caption = "Install";
        DropOverlay.Visibility = Visibility.Visible;
    }
    void Page_DragLeave(object s, DragEventArgs e) => DropOverlay.Visibility = Visibility.Collapsed;
    async void Page_Drop(object s, DragEventArgs e)
    {
        DropOverlay.Visibility = Visibility.Collapsed;
        if (!e.DataView.Contains(StandardDataFormats.StorageItems)) return;
        e.Handled = true;
        var items = await e.DataView.GetStorageItemsAsync();
        foreach (var item in items)
            if (item is IStorageItem si && !string.IsNullOrEmpty(si.Path)) await AppActions.InstallFile(si.Path);
    }
}
