using System.Text.Json.Nodes;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager.Pages;

// wsm.toml, the file that holds all of WSM's settings (docs/wsmfile.md). The daemon checks, diffs and applies it:
//   POST /api/config/validate|diff|apply {text, save}, GET /api/config/current|export|template, POST /api/config/rollback.
// The editor checks as you type. Apply changes only what differs and saves the text as runtime\config\wsm.toml.
public sealed partial class ConfigurationPage : Page
{
    // Kept while the Manager runs, so leaving the page never loses an edit.
    static string? draft;
    static string saved = "";
    static string savedPath = "";
    static bool savedExists;

    readonly DispatcherTimer checkTimer = new() { Interval = TimeSpan.FromMilliseconds(700) };
    bool loading, busy;
    int checkGeneration;

    public ConfigurationPage()
    {
        InitializeComponent();
        checkTimer.Tick += async (_, _) => { checkTimer.Stop(); await Check(quiet: true); };
    }

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        if (draft == null) await LoadSaved();
        else SetText(draft);
        UpdateLabels();
        await Check(quiet: true);
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e) { checkTimer.Stop(); draft = Text(); }

    // TextBox keeps \r line ends; the daemon and the file use \n.
    string Text() => Editor.Text.Replace("\r\n", "\n").Replace('\r', '\n');
    void SetText(string t) { loading = true; Editor.Text = t.Replace("\r\n", "\n"); loading = false; }
    bool Dirty => Text() != saved.Replace("\r\n", "\n");

    async Task LoadSaved()
    {
        var r = await Api.Get("/api/config/current");
        if (r.Offline || r.Status == 404) { ShowStatus(r.Offline ? Wsm.NoService : "This version of WSM has no wsm.toml support. Update WSM.", InfoBarSeverity.Error); SetEnabled(false); return; }
        SetEnabled(true);
        savedExists = r.Json.B("exists");
        saved = r.Json.S("text") ?? "";
        savedPath = r.Json.S("path") ?? "";
        SetText(saved);
        if (!savedExists)
            ShowStatus("There is no wsm.toml yet. Start from WSM's current settings (… > Export current settings) or from the template. Nothing changes until you Apply.",
                       InfoBarSeverity.Informational, "No wsm.toml yet");
    }

    void SetEnabled(bool on) => ValidateButton.IsEnabled = DiffButton.IsEnabled = ApplyButton.IsEnabled = MoreButton.IsEnabled = Editor.IsEnabled = on;

    void UpdateLabels()
    {
        FileLabel.Text = (savedPath.Length > 0 ? savedPath : "wsm.toml") + (Dirty ? "  •  not applied" : savedExists ? "  •  saved" : "");
        int caret = Math.Min(Editor.SelectionStart, Editor.Text.Length), line = 1, col = 1;
        for (int i = 0; i < caret; ++i) { if (Editor.Text[i] == '\r') { ++line; col = 1; } else ++col; }
        CursorLabel.Text = $"Ln {line}, Col {col}";
    }

    void ShowStatus(string message, InfoBarSeverity sev, string? title = null)
    {
        Status.Title = title ?? "";
        Status.Message = message;
        Status.Severity = sev;
        Status.IsOpen = true;
    }

    // ------------------------------------------------------------ problems

    sealed record Problem(string Text, int Line, int Col, bool Main);

    void ShowProblems(JsonNode? diagnostics)
    {
        Problems.Items.Clear();
        int errors = 0, warnings = 0;
        foreach (var d in diagnostics.Items())
        {
            bool error = d.S("severity") == "error";
            if (error) ++errors; else ++warnings;
            var file = d.B("main", true) ? "" : System.IO.Path.GetFileName(d.S("file") ?? "") + ": ";
            var p = new Problem(d.S("message") ?? "", d.I("line"), d.I("col"), d.B("main", true));
            var row = new Grid { ColumnSpacing = 10, Padding = new Thickness(4, 6, 4, 6), Tag = p };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            row.ColumnDefinitions.Add(new ColumnDefinition());
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            row.Children.Add(new FontIcon
            {
                Glyph = error ? "" : "", FontSize = 14,
                Foreground = (Microsoft.UI.Xaml.Media.Brush)Application.Current.Resources[error ? "SystemFillColorCriticalBrush" : "SystemFillColorCautionBrush"],
            });
            var path = d.S("path") ?? "";
            var msg = new TextBlock { Text = (path.Length > 0 ? path + ": " : "") + p.Text, TextWrapping = TextWrapping.Wrap };
            Grid.SetColumn(msg, 1); row.Children.Add(msg);
            var where = new TextBlock { Text = p.Line > 0 ? $"{file}{p.Line}:{p.Col}" : file.TrimEnd(' ', ':'), Style = (Style)Application.Current.Resources["Note"], VerticalAlignment = VerticalAlignment.Center };
            Grid.SetColumn(where, 2); row.Children.Add(where);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(row, $"{(error ? "Error" : "Warning")} at line {p.Line}: {msg.Text}");
            Problems.Items.Add(row);
        }
        ProblemsTab.Text = errors + warnings == 0 ? "Problems" : $"Problems ({errors + warnings})";
        if (Problems.Visibility == Visibility.Visible) EmptyNote.Text = errors + warnings == 0 ? "No problems." : "";
    }

    void Problems_ItemClick(object s, ItemClickEventArgs e)
    {
        if (e.ClickedItem is not Grid { Tag: Problem { Main: true, Line: > 0 } p }) return;
        // Column counts characters; the TextBox's own text has \r line ends.
        var t = Editor.Text;
        int i = 0, line = 1;
        while (line < p.Line && i < t.Length) { if (t[i] == '\r') ++line; ++i; }
        int col = 1;
        while (col < p.Col && i < t.Length && t[i] != '\r') { i += char.IsHighSurrogate(t[i]) ? 2 : 1; ++col; }
        Editor.Focus(FocusState.Programmatic);
        Editor.Select(Math.Min(i, t.Length), 0);
    }

    async Task<bool> Check(bool quiet)
    {
        int gen = ++checkGeneration;
        var r = await Api.Post("/api/config/validate", new JsonObject { ["text"] = Text() }, Api.Slow);
        if (gen != checkGeneration) return false;                                 // a newer check is on its way
        if (!r.Ok && r.Json.N("diagnostics") == null)
        {
            if (!quiet) Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't check the file.", InfoBarSeverity.Error);
            return false;
        }
        ShowProblems(r["diagnostics"]);
        bool valid = r.Json.B("valid");
        if (!quiet)
        {
            if (valid) Ui.Toast("No problems in wsm.toml.", InfoBarSeverity.Success);
            else SelectTab(ProblemsTab);
        }
        return valid;
    }

    // ------------------------------------------------------------ changes

    void ShowSteps(JsonNode? steps, bool planned)
    {
        Changes.Items.Clear();
        foreach (var s in steps.Items())
        {
            var status = s.S("status") ?? (s.B("deferred") ? "deferred" : "planned");
            var (glyph, brush) = status switch
            {
                "done" => ("", "SystemFillColorSuccessBrush"),
                "failed" or "undo_failed" => ("", "SystemFillColorCriticalBrush"),
                "undone" => ("", "SystemFillColorCautionBrush"),
                "deferred" or "skipped" => ("", "TextFillColorSecondaryBrush"),
                _ => ("", "AccentTextFillColorPrimaryBrush"),
            };
            var row = new Grid { ColumnSpacing = 10, Padding = new Thickness(4, 6, 4, 6) };
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            row.ColumnDefinitions.Add(new ColumnDefinition());
            row.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            row.Children.Add(new FontIcon { Glyph = glyph, FontSize = 14, Foreground = (Microsoft.UI.Xaml.Media.Brush)Application.Current.Resources[brush] });
            var text = new StackPanel { Spacing = 2 };
            text.Children.Add(new TextBlock { Text = s.S("summary") ?? s.S("key") ?? "", TextWrapping = TextWrapping.Wrap });
            var detail = s.S("message") ?? "";
            if (planned && s.B("deferred")) detail = "Later: needs macOS running";
            else if (planned && s.Bn("undoable") == false) detail = "Can't be undone";
            if (detail.Length > 0) text.Children.Add(new TextBlock { Text = detail, Style = (Style)Application.Current.Resources["Note"], TextWrapping = TextWrapping.Wrap });
            Grid.SetColumn(text, 1); row.Children.Add(text);
            var label = status switch
            {
                "done" => "Done", "failed" => "Failed", "undone" => "Undone", "undo_failed" => "Undo failed", "done_no_undo" => "Kept",
                "deferred" => "Later", "skipped" => "Skipped", "would_apply" => "Would change", _ => s.B("restart_needed") ? "Next macOS start" : "",
            };
            var where = new TextBlock { Text = label, Style = (Style)Application.Current.Resources["Note"], VerticalAlignment = VerticalAlignment.Center };
            Grid.SetColumn(where, 2); row.Children.Add(where);
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(row, $"{(s.S("summary") ?? "")} {label} {detail}");
            Changes.Items.Add(row);
        }
        ChangesTab.Text = Changes.Items.Count == 0 ? "Changes" : $"Changes ({Changes.Items.Count})";
        SelectTab(ChangesTab);
        if (Changes.Items.Count == 0) EmptyNote.Text = "Nothing to change: WSM already matches this file.";
    }

    void SelectTab(SelectorBarItem item) { Tabs.SelectedItem = item; ShowTab(); }
    void Tabs_SelectionChanged(SelectorBar s, SelectorBarSelectionChangedEventArgs e) => ShowTab();
    void ShowTab()
    {
        bool problems = Tabs.SelectedItem == ProblemsTab;
        Problems.Visibility = problems ? Visibility.Visible : Visibility.Collapsed;
        Changes.Visibility = problems ? Visibility.Collapsed : Visibility.Visible;
        EmptyNote.Text = problems ? (Problems.Items.Count == 0 ? "No problems." : "")
                                  : (Changes.Items.Count == 0 ? "Diff shows what Apply would change." : "");
    }

    // ------------------------------------------------------------ actions

    async Task Busy(Func<Task> work)
    {
        if (busy) return;
        busy = true; SetEnabled(false);
        try { await work(); }
        finally { busy = false; SetEnabled(true); UpdateLabels(); }
    }

    async void Validate_Click(object s, RoutedEventArgs e) => await Busy(() => Check(quiet: false));

    async void Diff_Click(object s, RoutedEventArgs e) => await Busy(async () =>
    {
        var r = await Api.Post("/api/config/diff", new JsonObject { ["text"] = Text() }, Api.Slow);
        if (r.Offline) { Ui.Toast(Wsm.NoService, InfoBarSeverity.Error); return; }
        ShowProblems(r["diagnostics"]);
        if (!r.Json.B("valid", r.Ok)) { SelectTab(ProblemsTab); Ui.Toast("Fix the problems first.", InfoBarSeverity.Warning); return; }
        if (!r.Ok) { Ui.Toast(r.Error ?? "Couldn't compare.", InfoBarSeverity.Error); return; }
        ShowSteps(r["plan"].N("steps"), planned: true);
        foreach (var n in r["plan"].N("notes").Items())
            if (n is JsonValue v && v.TryGetValue(out string? note)) ShowStatus(note, InfoBarSeverity.Informational);
    });

    async void Apply_Click(object s, RoutedEventArgs e) => await Apply();

    async Task Apply() => await Busy(async () =>
    {
        // Show the plan first: what changes, what can't be undone.
        var d = await Api.Post("/api/config/diff", new JsonObject { ["text"] = Text() }, Api.Slow);
        if (d.Offline) { Ui.Toast(Wsm.NoService, InfoBarSeverity.Error); return; }
        ShowProblems(d["diagnostics"]);
        if (!d.Json.B("valid", d.Ok)) { SelectTab(ProblemsTab); Ui.Toast("Fix the problems first.", InfoBarSeverity.Warning); return; }
        var steps = d["plan"].N("steps") as JsonArray;
        int changes = steps?.Count(x => x != null && !x.B("deferred")) ?? 0;
        int noUndo = steps?.Count(x => x != null && x.Bn("undoable") == false) ?? 0;
        if (changes > 0)
        {
            ShowSteps(steps, planned: true);
            var text = $"WSM will make {changes} change{(changes == 1 ? "" : "s")} to match this file and save it as your wsm.toml." +
                       (noUndo > 0 ? $" {noUndo} of them can't be undone (see Changes)." : "") +
                       (d["plan"].B("restart_needed") ? " Some take effect at the next start of macOS." : "");
            if (!await Ui.Confirm("Apply wsm.toml?", text, "Apply")) return;
        }
        ShowStatus("Applying… App installs can take a while; you can use the rest of the Manager meanwhile.", InfoBarSeverity.Informational, "Working");
        var r = await Api.Post("/api/config/apply", new JsonObject { ["text"] = Text(), ["save"] = true }, 3 * 60 * 60_000);
        Status.IsOpen = false;
        if (r.Offline) { Ui.Toast(Wsm.NoService, InfoBarSeverity.Error); return; }
        if (r["steps"] != null) ShowSteps(r["steps"], planned: false);
        if (r.Ok)
        {
            saved = Text(); savedExists = true;
            ShowStatus(changes == 0 ? "Nothing needed changing. Saved." :
                       "Applied and saved." + (r.Json.B("restart_needed") ? " Some changes take effect at the next start of macOS." : ""),
                       InfoBarSeverity.Success);
        }
        else
        {
            var why = r.Error ?? "Apply failed.";
            ShowStatus(r.Json.B("rolled_back") ? why + " The changes already made were undone." : why, InfoBarSeverity.Error, "Not applied");
        }
    });

    async void Rollback_Click(object s, RoutedEventArgs e) => await Busy(async () =>
    {
        if (!await Ui.Confirm("Undo the last apply?", "WSM puts back the settings it had before the last apply of wsm.toml. Apps it removed and changes inside macOS stay as they are.", "Undo")) return;
        var r = await Api.Post("/api/config/rollback", "{}", 30 * 60_000);
        if (r["steps"] != null) ShowSteps(r["steps"], planned: false);
        if (r.Ok) ShowStatus("The last apply was undone. The editor still shows your file.", InfoBarSeverity.Success);
        else Ui.Toast(r.Offline ? Wsm.NoService : r.Json.S("message") ?? r.Error ?? "Couldn't undo.", InfoBarSeverity.Error);
    });

    async Task<bool> ReplaceOk() => !Dirty || await Ui.Confirm("Replace the editor's text?", "Your edits that are not applied will be lost.", "Replace", destructive: true);

    async void Export_Click(object s, RoutedEventArgs e) => await Busy(async () =>
    {
        if (!await ReplaceOk()) return;
        var r = await Api.Get("/api/config/export", Api.Slow);
        if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't read the settings.", InfoBarSeverity.Error); return; }
        SetText(r.Json.S("text") ?? "");
        await Check(quiet: true);
        ShowStatus("These are WSM's settings as they are now. Apply saves them as your wsm.toml (it changes nothing else).", InfoBarSeverity.Informational);
    });

    async void ExportFile_Click(object s, RoutedEventArgs e)
    {
        var r = await Api.Get("/api/config/export", Api.Slow);
        if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : r.Error ?? "Couldn't read the settings.", InfoBarSeverity.Error); return; }
        var picker = new Windows.Storage.Pickers.FileSavePicker { SuggestedFileName = "wsm" };
        picker.FileTypeChoices.Add("WSM configuration", new List<string> { ".toml" });
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(App.Main!));
        try
        {
            if (await picker.PickSaveFileAsync() is { } file)
            {
                await File.WriteAllTextAsync(file.Path, (r.Json.S("text") ?? "").Replace("\n", "\r\n"), new System.Text.UTF8Encoding(false));
                Ui.Toast($"Saved {file.Name}.", InfoBarSeverity.Success);
            }
        }
        catch (Exception ex) { Ui.Toast("Couldn't save: " + ex.Message, InfoBarSeverity.Error); }
    }

    async void Open_Click(object s, RoutedEventArgs e)
    {
        if (!await ReplaceOk()) return;
        var picker = new Windows.Storage.Pickers.FileOpenPicker();
        picker.FileTypeFilter.Add(".toml");
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(App.Main!));
        try
        {
            if (await picker.PickSingleFileAsync() is not { } file) return;
            var info = new FileInfo(file.Path);
            if (info.Length > 1 << 20) { Ui.Toast("That file is larger than 1 MB.", InfoBarSeverity.Error); return; }
            SetText(await File.ReadAllTextAsync(file.Path));
            await Check(quiet: true);
            ShowStatus($"Loaded {file.Name}. Apply saves it as your wsm.toml. Relative [include] paths are read from WSM's config folder.", InfoBarSeverity.Informational);
        }
        catch (Exception ex) { Ui.Toast("Couldn't open: " + ex.Message, InfoBarSeverity.Error); }
        UpdateLabels();
    }

    async void Revert_Click(object s, RoutedEventArgs e)
    {
        if (!await ReplaceOk()) return;
        await LoadSaved();
        UpdateLabels();
        await Check(quiet: true);
    }

    async void Template_Click(object s, RoutedEventArgs e)
    {
        if (!await ReplaceOk()) return;
        var r = await Api.Get("/api/config/template");
        if (!r.Ok) { Ui.Toast(r.Offline ? Wsm.NoService : "This version of WSM has no template.", InfoBarSeverity.Error); return; }
        SetText(r.Json.S("text") ?? "");
        UpdateLabels();
        await Check(quiet: true);
    }

    void Docs_Click(object s, RoutedEventArgs e) =>
        _ = Windows.System.Launcher.LaunchUriAsync(new Uri("https://github.com/fav-devs/WSM/blob/main/docs/wsmfile.md"));

    // ------------------------------------------------------------ editor

    void Editor_TextChanged(object s, TextChangedEventArgs e)
    {
        UpdateLabels();
        if (loading) return;
        checkTimer.Stop(); checkTimer.Start();
    }
    void Editor_SelectionChanged(object s, RoutedEventArgs e) => UpdateLabels();

    async void Editor_PreviewKeyDown(object s, KeyRoutedEventArgs e)
    {
        var ctrl = Microsoft.UI.Input.InputKeyboardSource.GetKeyStateForCurrentThread(Windows.System.VirtualKey.Control).HasFlag(Windows.UI.Core.CoreVirtualKeyStates.Down);
        if (ctrl && e.Key == Windows.System.VirtualKey.S) { e.Handled = true; await Apply(); }
    }
}
