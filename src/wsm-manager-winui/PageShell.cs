using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
namespace WsmManager;

// The frame every page uses, after PowerToys Settings: the page title stays put above a scrolling column of cards,
// at most 900 px wide and centered, with an optional intro (picture tile, one or two lines, links) above the cards.
//   <local:PageShell Title="Desktop" Description="..." Glyph="&#xE7F4;"> cards </local:PageShell>
[ContentProperty(Name = nameof(Body))]
public sealed class PageShell : UserControl
{
    public const double ColumnWidth = 960;            // 900 px of cards plus 30 px padding on each side
    readonly TextBlock title = new() { Style = (Style)Application.Current.Resources["TitleTextBlockStyle"], TextTrimming = TextTrimming.CharacterEllipsis };
    readonly ContentPresenter headerRight = new() { VerticalAlignment = VerticalAlignment.Center };
    readonly Grid intro = new() { ColumnSpacing = 16, Margin = new Thickness(0, 0, 0, 24), Visibility = Visibility.Collapsed };
    readonly FontIcon thumbIcon = new() { FontSize = 36, Foreground = (Brush)Application.Current.Resources["AccentTextFillColorPrimaryBrush"] };
    readonly TextBlock introText = new() { TextWrapping = TextWrapping.Wrap, MaxWidth = 640, HorizontalAlignment = HorizontalAlignment.Left };
    readonly ContentPresenter introLinks = new();
    readonly ContentPresenter body = new() { HorizontalContentAlignment = HorizontalAlignment.Stretch };
    readonly Grid root = new();
    readonly ScrollViewer scroll = new() { HorizontalScrollMode = ScrollMode.Disabled, VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
    readonly StackPanel column = new() { MaxWidth = ColumnWidth, Padding = new Thickness(30, 0, 30, 40), HorizontalAlignment = HorizontalAlignment.Stretch };
    readonly Grid fixedColumn = new() { MaxWidth = ColumnWidth, Padding = new Thickness(30, 0, 30, 0), HorizontalAlignment = HorizontalAlignment.Stretch };
    bool scrolls = true;

    public PageShell()
    {
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

        var head = new Grid { MaxWidth = ColumnWidth, Padding = new Thickness(30, 10, 30, 18), HorizontalAlignment = HorizontalAlignment.Stretch, ColumnSpacing = 8 };
        head.ColumnDefinitions.Add(new ColumnDefinition());
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        AutomationProperties.SetHeadingLevel(title, AutomationHeadingLevel.Level1);
        head.Children.Add(title);
        Grid.SetColumn(headerRight, 1);
        head.Children.Add(headerRight);
        root.Children.Add(head);

        // Intro: a 130 x 86 picture tile like PowerToys' module thumbnails, then the text and links.
        intro.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        intro.ColumnDefinitions.Add(new ColumnDefinition());
        var thumb = new Border
        {
            Width = 130, Height = 86, CornerRadius = new CornerRadius(6), BorderThickness = new Thickness(1),
            Background = (Brush)Application.Current.Resources["CardBackgroundFillColorSecondaryBrush"],
            BorderBrush = (Brush)Application.Current.Resources["CardStrokeColorDefaultBrush"], Child = thumbIcon,
        };
        intro.Children.Add(thumb);
        var text = new StackPanel { Spacing = 10, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, 4, 0, 0), Children = { introText, introLinks } };
        Grid.SetColumn(text, 1);
        intro.Children.Add(text);

        column.Children.Add(intro);
        column.Children.Add(body);
        scroll.Content = column;
        Grid.SetRow(scroll, 1);
        Grid.SetRow(fixedColumn, 1);
        root.Children.Add(scroll);
        Content = root;
    }

    public string Title { get => title.Text; set => title.Text = value; }
    public string Description
    {
        get => introText.Text;
        set { introText.Text = value; intro.Visibility = string.IsNullOrEmpty(value) ? Visibility.Collapsed : Visibility.Visible; }
    }
    public string Glyph { get => thumbIcon.Glyph; set => thumbIcon.Glyph = value; }
    // Hyperlinks or buttons under the intro text.
    public object? Links { get => introLinks.Content; set => introLinks.Content = value; }
    // Buttons beside the title (the Apps page's Install app, the Desktop page's Open Mac desktop).
    public object? HeaderContent { get => headerRight.Content; set => headerRight.Content = value; }
    public object? Body { get => body.Content; set => body.Content = value; }

    // False for a page whose body scrolls by itself (the Apps grid): the body then fills the space under the title.
    public bool Scrolls
    {
        get => scrolls;
        set
        {
            if (scrolls == value) return;
            scrolls = value;
            column.Children.Clear(); fixedColumn.Children.Clear();
            root.Children.Remove(scroll); root.Children.Remove(fixedColumn);
            if (value) { column.Children.Add(intro); column.Children.Add(body); root.Children.Add(scroll); }
            else
            {
                fixedColumn.RowDefinitions.Clear();
                fixedColumn.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                fixedColumn.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
                Grid.SetRow(intro, 0); Grid.SetRow(body, 1);
                body.VerticalContentAlignment = VerticalAlignment.Stretch;
                fixedColumn.Children.Add(intro); fixedColumn.Children.Add(body);
                root.Children.Add(fixedColumn);
            }
        }
    }
}
