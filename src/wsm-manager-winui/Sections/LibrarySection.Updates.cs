using System.Text.Json.Nodes;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// Now part of the Apps section (LibrarySection) of the Apps page.
// The Apps section's part of the app library (docs/app-library.md): update badges, the Updates menu, per-app update
// policy and rollback, and the App settings dialog (Start menu folder, Explorer, update schedule).
public sealed partial class LibrarySection
{
    DispatcherTimer? libraryTimer;

    void StartLibrary()
    {
        MacLibrary.Changed += RenderLibrary;
        _ = MacLibrary.Refresh();
        libraryTimer = new DispatcherTimer { Interval = TimeSpan.FromMinutes(1) };
        libraryTimer.Tick += async (_, _) => { if (!MacLibrary.Busy) await MacLibrary.Refresh(); };
        libraryTimer.Start();
    }
    void StopLibrary()
    {
        MacLibrary.Changed -= RenderLibrary;
        libraryTimer?.Stop();
        libraryTimer = null;
    }

    void RenderLibrary()
    {
        UpdatesButton.Visibility = MacLibrary.Supported ? Visibility.Visible : Visibility.Collapsed;
        UpdatesCountText.Text = MacLibrary.Available > 0 ? MacLibrary.Available.ToString() : "";
        UpdatesCount.Visibility = MacLibrary.Available > 0 ? Visibility.Visible : Visibility.Collapsed;
        UpdateAllItem.Text = MacLibrary.Available > 0 ? $"Update all ({MacLibrary.Available})" : "Update all";
        UpdateAllItem.IsEnabled = MacLibrary.Available > 0 && !MacLibrary.Busy;
        CheckNowItem.IsEnabled = !MacLibrary.Busy && !MacLibrary.Checking;
        LibraryBar.IsOpen = MacLibrary.Busy || MacLibrary.Checking;
        LibraryBar.Message = MacLibrary.Busy ? MacLibrary.Stage : "Checking for updates";
        Render();
    }

    // Called from Sync for each app tile: the badge and its note.
    static void SyncUpdate(Tile t)
    {
        var m = MacLibrary.Of(t.Id);
        t.Update = m.B("update_available");
        if (t.Update && t.Note is not ("Opening" or "Open")) t.Note = $"Update: {m.S("latest")}";
        if (t.Update) t.Tip = $"{t.Tip} · {m.S("latest")} is available";
    }

    void AddLibraryItems(MenuFlyout menu, Tile t)
    {
        var m = MacLibrary.Of(t.Id);
        if (!MacLibrary.Supported || m == null) return;
        menu.Items.Add(new MenuFlyoutSeparator());
        if (m.B("update_available"))
        {
            var up = new MenuFlyoutItem { Text = $"Update to {m.S("latest")}", Icon = new FontIcon { Glyph = "" }, IsEnabled = !MacLibrary.Busy };
            up.Click += async (_, _) => await MacLibrary.Update(t.Id, t.Name);
            menu.Items.Add(up);
        }
        if (m.B("updatable"))
        {
            var sub = new MenuFlyoutSubItem { Text = "Updates", Icon = new FontIcon { Glyph = "" } };
            var current = m.S("policy") ?? "";
            foreach (var (policy, label) in new[] { ("", $"Default ({MacLibrary.PolicyLabel(MacLibrary.Settings.S("update_policy") ?? "ask").ToLowerInvariant()})"),
                                                    ("auto", "Update automatically"), ("ask", "Ask before updating"), ("off", "Don't check") })
            {
                var item = new RadioMenuFlyoutItem { Text = label, GroupName = "policy", IsChecked = current == policy };
                item.Click += async (_, _) => await MacLibrary.SetPolicy(t.Id, policy);
                sub.Items.Add(item);
            }
            var from = MacLibrary.SourceLabel(m.S("source") ?? "");
            if (from.Length > 0) { sub.Items.Add(new MenuFlyoutSeparator()); sub.Items.Add(new MenuFlyoutItem { Text = $"Updates come from {from}", IsEnabled = false }); }
            menu.Items.Add(sub);
        }
        if (m.B("rollback"))
        {
            var back = new MenuFlyoutItem { Text = "Go back to the previous version", Icon = new FontIcon { Glyph = "" }, IsEnabled = !MacLibrary.Busy };
            back.Click += async (_, _) => await MacLibrary.Rollback(t.Id, t.Name);
            menu.Items.Add(back);
        }
    }

    async void CheckNow_Click(object s, RoutedEventArgs e) => await MacLibrary.CheckNow();
    async void UpdateAll_Click(object s, RoutedEventArgs e) => await MacLibrary.UpdateAll();

    async void AppSettings_Click(object s, RoutedEventArgs e)
    {
        var integ = await Api.Get("/api/settings/integration");
        if (!integ.Ok) { Ui.Fail(integ, integ.Error ?? "The settings couldn't be read."); return; }
        await MacLibrary.Refresh();
        var st = MacLibrary.Settings;

        var folder = new TextBox { Header = "Start menu folder", Text = integ.Json.S("start_menu_folder") ?? "Mac Apps", PlaceholderText = "Empty: the top of the Start menu",
                                   MaxLength = 80 };
        var desktop = new ToggleSwitch { Header = "Desktop icon for each new app", IsOn = integ.Json.B("desktop_shortcuts", true) };
        var context = new ToggleSwitch { Header = "\"Add to WSM\" in Explorer's menu for .dmg, .pkg and .app", IsOn = integ.Json.B("context_menu", true) };
        var openWith = integ.Json.A("open_with").Items().OfType<JsonValue>().Select(v => v.TryGetValue(out string? x) ? x : "").ToHashSet();
        var dmg = new CheckBox { Content = ".dmg disk images", IsChecked = openWith.Contains(".dmg") };
        var pkg = new CheckBox { Content = ".pkg installer packages", IsChecked = openWith.Contains(".pkg") };
        var app = new CheckBox { Content = ".app bundles", IsChecked = openWith.Contains(".app") };

        var policy = new ComboBox { Header = "When an update is available", ItemsSource = new[] { "Update automatically", "Ask before updating", "Don't check" },
                                    SelectedIndex = (st.S("update_policy") ?? "ask") switch { "auto" => 0, "off" => 2, _ => 1 }, MinWidth = 260 };
        var often = new ComboBox { Header = "Check", ItemsSource = new[] { "Daily", "Weekly", "Never" },
                                   SelectedIndex = (st.S("update_check") ?? "daily") switch { "weekly" => 1, "off" => 2, _ => 0 }, MinWidth = 260 };
        var time = new TextBox { Header = "At (24-hour time, empty: whenever macOS runs)", Text = st.S("update_time") ?? "", PlaceholderText = "03:30", MaxLength = 5, Width = 120,
                                 HorizontalAlignment = HorizontalAlignment.Left };
        var startVm = new ToggleSwitch { Header = "Start macOS for the check at that time", IsOn = st.B("start_vm") };
        var error = new TextBlock { Foreground = (Microsoft.UI.Xaml.Media.Brush)Application.Current.Resources["SystemFillColorCriticalBrush"], TextWrapping = TextWrapping.Wrap,
                                    Visibility = Visibility.Collapsed };

        var panel = new StackPanel { Spacing = 12, MinWidth = 420 };
        panel.Children.Add(new TextBlock { Text = "Windows", Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"] });
        panel.Children.Add(folder); panel.Children.Add(desktop); panel.Children.Add(context);
        panel.Children.Add(new TextBlock { Text = "Double-click opens with WSM" });
        panel.Children.Add(dmg); panel.Children.Add(pkg); panel.Children.Add(app);
        panel.Children.Add(new TextBlock { Text = "Updates", Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"], Margin = new Thickness(0, 8, 0, 0) });
        panel.Children.Add(policy); panel.Children.Add(often); panel.Children.Add(time); panel.Children.Add(startVm);
        panel.Children.Add(new TextBlock { Text = "WSM never starts macOS just to check, unless you turn that on above. These settings are also [apps] and [integration] in wsm.toml.",
                                           TextWrapping = TextWrapping.Wrap, Style = (Style)Application.Current.Resources["Note"] });
        panel.Children.Add(error);
        var d = new ContentDialog { Title = "App settings", Content = new ScrollViewer { Content = panel, MaxHeight = 560 }, PrimaryButtonText = "Save",
                                    CloseButtonText = "Cancel", DefaultButton = ContentDialogButton.Primary };
        d.PrimaryButtonClick += (_, args) =>
        {
            var t = time.Text.Trim();
            if (t.Length > 0 && !System.Text.RegularExpressions.Regex.IsMatch(t, "^([01][0-9]|2[0-3]):[0-5][0-9]$"))
            { error.Text = "Write the time as HH:MM, for example 03:30."; error.Visibility = Visibility.Visible; args.Cancel = true; return; }
            if (System.Text.RegularExpressions.Regex.IsMatch(folder.Text, "[<>:\"/\\\\|?*]"))
            { error.Text = "A folder name can't contain < > : \" / \\ | ? or *."; error.Visibility = Visibility.Visible; args.Cancel = true; }
        };
        if (await Ui.ShowDialog(d) != ContentDialogResult.Primary) return;
        var ow = new JsonArray();
        if (dmg.IsChecked == true) ow.Add(".dmg");
        if (pkg.IsChecked == true) ow.Add(".pkg");
        if (app.IsChecked == true) ow.Add(".app");
        var lib = new JsonObject
        {
            ["update_policy"] = policy.SelectedIndex switch { 0 => "auto", 2 => "off", _ => "ask" },
            ["update_check"] = often.SelectedIndex switch { 1 => "weekly", 2 => "off", _ => "daily" },
            ["update_time"] = time.Text.Trim(),
            ["start_vm"] = startVm.IsOn,
        };
        var integration = new JsonObject
        {
            ["start_menu_folder"] = folder.Text.Trim(), ["desktop_shortcuts"] = desktop.IsOn, ["context_menu"] = context.IsOn, ["open_with"] = ow,
        };
        if (await MacLibrary.SaveSettings(lib, integration)) Ui.Toast("Saved. The Start menu folder updates in a few seconds.", InfoBarSeverity.Success);
    }
}
