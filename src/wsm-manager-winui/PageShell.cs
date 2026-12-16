using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.Media;
namespace WsmManager;

// The frame every page uses, after PowerToys Settings: the page title stays put above a scrolling column of cards,
// at most 900 px wide and centered. No intro text: a page that has a picture (Desktop's monitor, Network's diagram,
// Performance's tiles) puts it first in its body.
//   <local:PageShell Title="Desktop"> picture, cards </local:PageShell>
[ContentProperty(Name = nameof(Body))]
public sealed class PageShell : UserControl
{
    public const double ColumnWidth = 960;            // 900 px of cards plus 30 px padding on each side
    readonly TextBlock title = new() { Style = (Style)Application.Current.Resources["TitleTextBlockStyle"], TextTrimming = TextTrimming.CharacterEllipsis };
    readonly ContentPresenter headerRight = new() { VerticalAlignment = VerticalAlignment.Center };
    readonly ContentPresenter body = new() { HorizontalContentAlignment = HorizontalAlignment.Stretch };
    readonly Grid root = new();
    readonly ScrollViewer scroll = new() { HorizontalScrollMode = ScrollMode.Disabled, VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
    readonly StackPanel column = new() { MaxWidth = ColumnWidth, Padding = new Thickness(30, 0, 30, 40), HorizontalAlignment = HorizontalAlignment.Stretch };
    readonly Grid fixedColumn = new() { MaxWidth = ColumnWidth, Padding = new Thickness(30, 0, 30, 0), HorizontalAlignment = HorizontalAlignment.Stretch };
    bool scrolls = true;
    readonly Grid fixedWrap;
    Grid headWrap = null!;
    // False for a tabbed page: the sidebar names it, so no empty title row above the body.
    public bool ShowHeader { get => headWrap.Visibility == Visibility.Visible; set => headWrap.Visibility = value ? Visibility.Visible : Visibility.Collapsed; }

    // Centers a column of at most ColumnWidth in the available width. The side columns share what is left, so the
    // title row and the cards always line up, however wide the window is.
    static Grid Centered(FrameworkElement child)
    {
        var g = new Grid { HorizontalAlignment = HorizontalAlignment.Stretch };
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1000, GridUnitType.Star), MaxWidth = ColumnWidth });
        g.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        child.MaxWidth = double.PositiveInfinity; child.HorizontalAlignment = HorizontalAlignment.Stretch;
        Grid.SetColumn(child, 1); g.Children.Add(child);
        return g;
    }

    public PageShell()
    {
        fixedWrap = Centered(fixedColumn);
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });

        var head = new Grid { MaxWidth = ColumnWidth, Padding = new Thickness(30, 10, 30, 18), HorizontalAlignment = HorizontalAlignment.Stretch, ColumnSpacing = 8 };
        head.ColumnDefinitions.Add(new ColumnDefinition());
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        AutomationProperties.SetHeadingLevel(title, AutomationHeadingLevel.Level1);
        head.Children.Add(title);
        Grid.SetColumn(headerRight, 1);
        head.Children.Add(headerRight);
        headWrap = Centered(head); root.Children.Add(headWrap);

        column.Children.Add(body);
        scroll.Content = Centered(column);
        Grid.SetRow(scroll, 1);
        Grid.SetRow(fixedWrap, 1);
        root.Children.Add(scroll);
        Content = root;
    }

    public string Title { get => title.Text; set => title.Text = value; }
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
            root.Children.Remove(scroll); root.Children.Remove(fixedWrap);
            if (value) { column.Children.Add(body); root.Children.Add(scroll); }
            else
            {
                body.VerticalContentAlignment = VerticalAlignment.Stretch;
                fixedColumn.Children.Add(body);
                root.Children.Add(fixedWrap);
            }
        }
    }
}
