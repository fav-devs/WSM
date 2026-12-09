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

        column.Children.Add(body);
        scroll.Content = column;
        Grid.SetRow(scroll, 1);
        Grid.SetRow(fixedColumn, 1);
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
            root.Children.Remove(scroll); root.Children.Remove(fixedColumn);
            if (value) { column.Children.Add(body); root.Children.Add(scroll); }
            else
            {
                body.VerticalContentAlignment = VerticalAlignment.Stretch;
                fixedColumn.Children.Add(body);
                root.Children.Add(fixedColumn);
            }
        }
    }
}
