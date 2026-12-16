using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
namespace WsmManager;

// Pictures drawn from FontIcons and XAML shapes: status badges, the monitor in the Mac page's Desktop section, small diagram pieces.
// Colors come from styles in App.xaml or theme brushes, so light, dark and high contrast all work.

// A status pill: colored glyph and a word or two. Tone: good, busy, bad, neutral or accent.
//   <local:Badge x:Name="State" Text="Running" Tone="good"/>
public sealed class Badge : UserControl
{
    readonly Border box = new() { HorizontalAlignment = HorizontalAlignment.Left, VerticalAlignment = VerticalAlignment.Center };
    readonly FontIcon icon = new() { VerticalAlignment = VerticalAlignment.Center };
    readonly TextBlock label = new() { FontSize = 12, VerticalAlignment = VerticalAlignment.Center };
    string tone = "neutral", glyph = "";

    public Badge()
    {
        box.Child = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6, Children = { icon, label } };
        Content = box;
        IsTabStop = false;
        Apply();
    }
    public string Text { get => label.Text; set { label.Text = value; AutomationProperties.SetName(this, value); } }
    public string Tone { get => tone; set { tone = value ?? "neutral"; Apply(); } }
    // Leave empty for the tone's own glyph.
    public string Glyph { get => glyph; set { glyph = value ?? ""; Apply(); } }

    public void Set(string text, string tone, string glyph = "") { Text = text; this.tone = tone; this.glyph = glyph; Apply(); }
    // The page's request went unanswered: show WSM's state (Starting WSM, didn't start, busy) from the lifecycle model.
    public void SetWaiting() { var (t, tone) = LifeView.WaitingBadge(Lifecycle.Service); Set(t, tone); }

    void Apply()
    {
        var name = tone switch { "good" => "Good", "busy" => "Busy", "bad" => "Bad", "accent" => "Accent", _ => "Neutral" };
        box.Style = (Style)Application.Current.Resources["Badge" + name];
        icon.Style = (Style)Application.Current.Resources["BadgeGlyph" + name];
        icon.Glyph = glyph.Length > 0 ? glyph : tone switch
        {
            "good" => "\uE73E",       // check mark
            "busy" => "\uE895",       // sync
            "bad" => "\uE783",        // error
            "accent" => "\uE946",     // info
            _ => "\uE7E8",            // power
        };
    }

    // The runtime's state as a badge tone.
    public static string ToneOf(Tone t) => t switch { WsmManager.Tone.Ready => "good", WsmManager.Tone.Busy => "busy", WsmManager.Tone.Bad => "bad", _ => "neutral" };
}

public static class Vis
{
    public static Brush Res(string key) => (Brush)Application.Current.Resources[key];

    // A round glyph node for diagrams: a circle with an icon, a title under it and an optional monospace caption.
    public static StackPanel Node(string glyph, string title, string? caption, bool lit, out TextBlock captionText)
    {
        var circle = new Border
        {
            Width = 56, Height = 56, CornerRadius = new CornerRadius(28), BorderThickness = new Thickness(2), HorizontalAlignment = HorizontalAlignment.Center,
            BorderBrush = Res(lit ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush"),
            Background = Res("CardBackgroundFillColorSecondaryBrush"),
            Child = new FontIcon { Glyph = glyph, FontSize = 24, Foreground = Res(lit ? "AccentTextFillColorPrimaryBrush" : "TextFillColorSecondaryBrush") },
        };
        captionText = new TextBlock
        {
            Text = caption ?? "", FontFamily = new FontFamily("Cascadia Mono, Consolas"), FontSize = 12, HorizontalAlignment = HorizontalAlignment.Center,
            Foreground = Res("TextFillColorSecondaryBrush"), IsTextSelectionEnabled = true,
            Visibility = string.IsNullOrEmpty(caption) ? Visibility.Collapsed : Visibility.Visible,
        };
        var panel = new StackPanel { Spacing = 6, MinWidth = 96, Children = { circle, new TextBlock { Text = title, HorizontalAlignment = HorizontalAlignment.Center, Style = (Style)Application.Current.Resources["BodyStrongTextBlockStyle"] }, captionText } };
        AutomationProperties.SetName(panel, string.IsNullOrEmpty(caption) ? title : $"{title}, {caption}");
        return panel;
    }

    // A link between two diagram nodes, level with the circles' centers: solid accent when up, dashed grey when not.
    // tone: good (green), busy (amber), bad (red), accent; anything else is a dashed grey line.
    public static FrameworkElement Link(bool up, string? label = null) => Link(up ? "accent" : "off", label);
    public static FrameworkElement Link(string tone, string? label = null)
    {
        bool lit = tone is "good" or "busy" or "bad" or "accent";
        var line = new Line
        {
            X1 = 0, X2 = 1, Stretch = Stretch.Fill, StrokeThickness = lit ? 3 : 2, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 27, 0, 0),
            Stroke = Res(tone switch
            {
                "good" => "SystemFillColorSuccessBrush", "busy" => "SystemFillColorCautionBrush", "bad" => "SystemFillColorCriticalBrush",
                "accent" => "AccentFillColorDefaultBrush", _ => "ControlStrongStrokeColorDefaultBrush",
            }),
        };
        if (!lit || tone == "bad") line.StrokeDashArray = new DoubleCollection { 3, 3 };
        var g = new Grid { MinWidth = 40 };
        g.Children.Add(line);
        if (!string.IsNullOrEmpty(label))
            g.Children.Add(new TextBlock { Text = label, FontSize = 11, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 8, 0, 0), Foreground = Res("TextFillColorSecondaryBrush") });
        return g;
    }
}

// The Desktop section's picture: a monitor showing where the Mac desktop lands for the chosen scaling and window style.
public sealed class MonitorPreview : UserControl
{
    const double ScreenW = 188, ScreenH = 106, MacAspect = 1.6;          // a 16:9 monitor, a 16:10 Mac desktop
    readonly Border bezel = new() { CornerRadius = new CornerRadius(8), BorderThickness = new Thickness(2), Padding = new Thickness(4) };
    readonly Grid screen = new() { Width = ScreenW, Height = ScreenH, Clip = new RectangleGeometry { Rect = new Windows.Foundation.Rect(0, 0, ScreenW, ScreenH) } };
    string scale = "fit"; bool fullscreen = true, active;

    public MonitorPreview()
    {
        bezel.Child = screen;
        var stand = new StackPanel { HorizontalAlignment = HorizontalAlignment.Center };
        stand.Children.Add(new Rectangle { Width = 26, Height = 12, Fill = Res("ControlStrongStrokeColorDefaultBrush") });
        stand.Children.Add(new Rectangle { Width = 76, Height = 5, RadiusX = 2, RadiusY = 2, Fill = Res("ControlStrongStrokeColorDefaultBrush") });
        Content = new StackPanel { Children = { bezel, stand } };
        IsTabStop = false;
        Draw();
    }
    static Brush Res(string key) => Vis.Res(key);

    public void Set(string scale, bool fullscreen, bool active)
    {
        this.scale = scale; this.fullscreen = fullscreen; this.active = active;
        Draw();
    }

    void Draw()
    {
        bezel.BorderBrush = Res(active ? "AccentFillColorDefaultBrush" : "ControlStrongStrokeColorDefaultBrush");
        bezel.Background = Res("ControlFillColorDefaultBrush");
        screen.Background = Res("SolidBackgroundFillColorBaseBrush");
        screen.Children.Clear();

        // The area the desktop gets: the whole screen, or a window with a title bar.
        double cw = ScreenW, ch = ScreenH, cx = 0, cy = 0;
        if (!fullscreen)
        {
            double ww = ScreenW * 0.78, wh = ScreenH * 0.8, wx = (ScreenW - ww) / 2, wy = (ScreenH - wh) / 2;
            var window = new Border
            {
                Width = ww, Height = wh, Margin = new Thickness(wx, wy, 0, 0), HorizontalAlignment = HorizontalAlignment.Left, VerticalAlignment = VerticalAlignment.Top,
                CornerRadius = new CornerRadius(3), BorderThickness = new Thickness(1), BorderBrush = Res("ControlStrongStrokeColorDefaultBrush"), Background = Res("LayerFillColorDefaultBrush"),
            };
            var bar = new Grid { Height = 9, VerticalAlignment = VerticalAlignment.Top, Background = Res("ControlFillColorSecondaryBrush") };
            window.Child = bar;
            screen.Children.Add(window);
            cw = ww - 2; ch = wh - 11; cx = wx + 1; cy = wy + 10;
        }

        double w, h = 0;
        if (scale == "stretch") { w = cw; h = ch; }                            // stretch: fills the area, shapes distorted
        else switch (scale)
        {
            case "fill": w = Math.Max(cw, ch * MacAspect); break;                 // covers the area, edges cropped
            case "integer": w = Math.Min(cw, ch * MacAspect) * 0.72; break;       // whole-number steps leave a border
            case "native": w = Math.Min(cw, ch * MacAspect) * 0.86; break;        // one Mac pixel per screen pixel
            default: w = Math.Min(cw, ch * MacAspect); break;                    // fit: bars where the shapes differ
        }
        if (scale != "stretch") h = w / MacAspect;
        var mac = new Grid
        {
            Width = w, Height = h, HorizontalAlignment = HorizontalAlignment.Left, VerticalAlignment = VerticalAlignment.Top,
            Margin = new Thickness(cx + (cw - w) / 2, cy + (ch - h) / 2, 0, 0),
            Background = Res("AccentFillColorDefaultBrush"), Opacity = active ? 1 : 0.55,
            Clip = new RectangleGeometry { Rect = new Windows.Foundation.Rect(Math.Max(0, (w - cw) / 2), Math.Max(0, (h - ch) / 2), Math.Min(w, cw), Math.Min(h, ch)) },
        };
        // A menu bar and a Dock so it reads as a Mac desktop.
        mac.Children.Add(new Rectangle { Height = Math.Max(2, h * 0.06), VerticalAlignment = VerticalAlignment.Top, Fill = Res("TextOnAccentFillColorPrimaryBrush"), Opacity = 0.55 });
        mac.Children.Add(new Rectangle
        {
            Width = w * 0.42, Height = Math.Max(3, h * 0.08), RadiusX = 2, RadiusY = 2, VerticalAlignment = VerticalAlignment.Bottom,
            Margin = new Thickness(0, 0, 0, Math.Max(2, h * 0.05)), Fill = Res("TextOnAccentFillColorPrimaryBrush"), Opacity = 0.7,
        });
        screen.Children.Add(mac);
        if (!active)
            screen.Children.Add(new FontIcon
            {
                Glyph = "\uE7E8", FontSize = 22, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(cx * 2 + cw - ScreenW, cy * 2 + ch - ScreenH, 0, 0), Foreground = Res("TextFillColorPrimaryBrush"),
            });
        AutomationProperties.SetName(this, $"Mac desktop preview: {(fullscreen ? "full screen" : "in a window")}, {scale} scaling, {(active ? "open" : "closed")}");
    }
}

public static class CardText
{
    // A card's description line, or none: most cards have no description, only warnings and consequences get one.
    public static void Note(this CommunityToolkit.WinUI.Controls.SettingsCard c, string? text) => c.Description = string.IsNullOrEmpty(text) ? null! : text;
    public static void Note(this CommunityToolkit.WinUI.Controls.SettingsExpander c, string? text) => c.Description = string.IsNullOrEmpty(text) ? null! : text;
}
