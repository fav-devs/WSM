using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Windows.System;
using Windows.UI.Core;
namespace WsmManager;

// Actions shared by pages and the Ctrl+K palette: Windows Terminal, the Mac Files provider, developer tools.
// None of them starts macOS: wsmd refuses with 409 when it is off, and the message is shown as is.
public static class MacTools
{
    public static async Task OpenTerminal()
    {
        var r = await Api.Post("/api/terminal/open", "");
        if (r.Ok) Ui.Toast("Opening a terminal in macOS.", InfoBarSeverity.Success);
        else Ui.Fail(r, r.Error ?? "Couldn't open a terminal.");
    }

    // action: open, start or stop.
    public static async Task Files(string action)
    {
        var r = await Api.Post("/api/files/" + action, "", Api.Slow);
        if (r.Ok)
        {
            if (action == "start" && !r.Json.B("running")) Ui.Toast("The file provider didn't start.", InfoBarSeverity.Error);
            else Ui.Toast(action switch { "open" => "Opening the WSM Mac folder.", "start" => "File provider started.", _ => "File provider stopped." }, InfoBarSeverity.Success);
        }
        else Ui.Fail(r, r.Error ?? "That didn't work.");
    }

    public static async Task CheckDevTools()
    {
        var r = await Api.Post("/api/dev/refresh", "");
        // macOS is off: start it (the chip shows the stages) and check once it is ready.
        if (r.Error == "Mac is off" && await Lifecycle.EnsureMacReadyAsync()) r = await Api.Post("/api/dev/refresh", "");
        if (!r.Ok) Ui.Fail(r, r.Error == "Mac is off" ? "macOS didn't start, so the tools couldn't be checked." : r.Error ?? "That didn't work.");
    }

    // "just now", "40 s ago", "3 min ago", "2 h ago"; negative means never.
    public static string Ago(double ms)
    {
        if (ms < 0) return "never";
        var s = Math.Round(ms / 1000);
        if (s < 5) return "just now";
        if (s < 60) return $"{s} s ago";
        var m = Math.Round(s / 60);
        return m < 60 ? $"{m} min ago" : $"{Math.Round(m / 60)} h ago";
    }
}

// A shortcut drawn as key caps, like PowerToys: [Ctrl] [Alt] [Space]. Empty chord shows "Off".
public sealed class KeyCaps : UserControl
{
    readonly StackPanel row = new() { Orientation = Orientation.Horizontal, Spacing = 4, VerticalAlignment = VerticalAlignment.Center };
    string chord = "";
    public KeyCaps() { Content = row; IsTabStop = false; Draw(); }
    public bool Accent { get; set; } = true;
    public string Chord { get => chord; set { chord = value ?? ""; Draw(); } }

    void Draw()
    {
        row.Children.Clear();
        if (chord.Length == 0) { row.Children.Add(new TextBlock { Text = "Off", Style = (Style)Application.Current.Resources["Note"], VerticalAlignment = VerticalAlignment.Center }); AutomationProperties.SetName(this, "Off"); return; }
        foreach (var k in Split(chord))
        {
            var cap = new Border
            {
                MinWidth = 32, Height = 30, Padding = new Thickness(10, 0, 10, 0), CornerRadius = new CornerRadius(4),
                BorderThickness = new Thickness(1),
                Background = Vis.Res(Accent ? "AccentFillColorDefaultBrush" : "ControlFillColorSecondaryBrush"),
                BorderBrush = Vis.Res(Accent ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush"),
                Child = new TextBlock
                {
                    Text = k, FontWeight = Microsoft.UI.Text.FontWeights.SemiBold, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center,
                    Foreground = Vis.Res(Accent ? "TextOnAccentFillColorPrimaryBrush" : "TextFillColorPrimaryBrush"),
                },
            };
            row.Children.Add(cap);
        }
        AutomationProperties.SetName(this, chord);
    }

    // "Ctrl++" ends with a plus key.
    static IEnumerable<string> Split(string c)
    {
        var parts = c.Split('+').ToList();
        if (c.EndsWith("++")) { parts.RemoveAll(p => p.Length == 0); parts.Add("+"); }
        return parts.Where(p => p.Length > 0);
    }
}

// Captures a new shortcut in a dialog. save(chord) returns null on success or the daemon's error, which keeps the dialog open.
public static class ShortcutDialog
{
    public static async Task Show(string title, string current, Func<string, Task<string?>> save)
    {
        var caps = new KeyCaps { Chord = current, HorizontalAlignment = HorizontalAlignment.Center };
        var hint = new TextBlock { Text = "Press the new shortcut, with Ctrl, Alt, Shift or Win.", Style = (Style)Application.Current.Resources["Note"], TextWrapping = TextWrapping.Wrap };
        var error = new TextBlock { Foreground = Vis.Res("SystemFillColorCriticalBrush"), TextWrapping = TextWrapping.Wrap, Visibility = Visibility.Collapsed };
        AutomationProperties.SetLiveSetting(error, Microsoft.UI.Xaml.Automation.Peers.AutomationLiveSetting.Assertive);
        var box = new Border
        {
            Background = Vis.Res("ControlFillColorSecondaryBrush"), CornerRadius = new CornerRadius(8), Padding = new Thickness(16), MinHeight = 64,
            Child = caps, IsTabStop = true,
        };
        AutomationProperties.SetName(box, "New shortcut");
        var panel = new StackPanel { Spacing = 12, MinWidth = 360, Children = { hint, box, error } };
        var d = new ContentDialog
        {
            Title = title, Content = panel, PrimaryButtonText = "Save", CloseButtonText = "Cancel",
            DefaultButton = ContentDialogButton.None, IsPrimaryButtonEnabled = false,
        };
        string chord = "";
        d.AddHandler(UIElement.PreviewKeyDownEvent, new KeyEventHandler((_, e) =>
        {
            if (e.Key == VirtualKey.Escape || e.Key == VirtualKey.Tab && !Down(VirtualKey.Control) && !Down(VirtualKey.Menu)) return;
            if (FocusManager.GetFocusedElement(d.XamlRoot) is Button) { if (e.Key is VirtualKey.Enter or VirtualKey.Space) return; }
            e.Handled = true;
            var mods = new List<string>();
            if (Down(VirtualKey.Control)) mods.Add("Ctrl");
            if (Down(VirtualKey.Menu)) mods.Add("Alt");
            if (Down(VirtualKey.Shift)) mods.Add("Shift");
            if (Down(VirtualKey.LeftWindows) || Down(VirtualKey.RightWindows)) mods.Add("Win");
            var key = Name(e.Key);
            caps.Chord = string.Join("+", key.Length > 0 ? mods.Append(key) : mods);
            bool ok = key.Length > 0 && mods.Count > 0;
            chord = ok ? caps.Chord : "";
            d.IsPrimaryButtonEnabled = ok;
            error.Visibility = Visibility.Collapsed;
            hint.Text = key.Length > 0 && mods.Count == 0 ? "Include Ctrl, Alt, Shift or Win." : "Press the new shortcut, with Ctrl, Alt, Shift or Win.";
        }), true);
        d.PrimaryButtonClick += async (_, args) =>
        {
            var deferral = args.GetDeferral();
            var why = await save(chord);
            if (why != null) { args.Cancel = true; error.Text = why; error.Visibility = Visibility.Visible; }
            deferral.Complete();
        };
        d.Opened += (_, _) => box.Focus(FocusState.Programmatic);
        await Ui.ShowDialog(d);
    }

    static bool Down(VirtualKey k) => InputKeyboardSource.GetKeyStateForCurrentThread(k).HasFlag(CoreVirtualKeyStates.Down);

    // Names wsmd's chord parser accepts (src/wsm-runtime/include/wsm/hotkeys.hpp). Empty for a modifier or an unsupported key.
    static string Name(VirtualKey k) => k switch
    {
        >= VirtualKey.A and <= VirtualKey.Z => ((char)k).ToString(),
        >= VirtualKey.Number0 and <= VirtualKey.Number9 => ((char)k).ToString(),
        >= VirtualKey.NumberPad0 and <= VirtualKey.NumberPad9 => ((int)(k - VirtualKey.NumberPad0)).ToString(),
        >= VirtualKey.F1 and <= VirtualKey.F24 => "F" + (k - VirtualKey.F1 + 1),
        VirtualKey.Space => "Space", VirtualKey.Enter => "Enter", VirtualKey.Tab => "Tab", VirtualKey.Back => "Backspace",
        VirtualKey.Insert => "Insert", VirtualKey.Delete => "Delete", VirtualKey.Home => "Home", VirtualKey.End => "End",
        VirtualKey.PageUp => "PageUp", VirtualKey.PageDown => "PageDown",
        VirtualKey.Left => "Left", VirtualKey.Up => "Up", VirtualKey.Right => "Right", VirtualKey.Down => "Down",
        (VirtualKey)0xC0 => "`", (VirtualKey)0xBD => "-", (VirtualKey)0xBB => "=",
        _ => "",
    };
}
