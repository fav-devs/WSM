using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Markup;
namespace WsmManager;

// One section of a merged page (SectionPage): what used to be a whole page, without the page's own title row and
// scrolling. Its title is a subheading, with the section's own buttons (Refresh, Install app...) beside it.
//   <local:SectionShell Title="Running on the Mac"> <local:SectionShell.HeaderContent>buttons</...> cards </local:SectionShell>
// Fill: the body takes the height it is given and scrolls by itself (the Apps grid); only in a tabbed SectionPage.
[ContentProperty(Name = nameof(Body))]
public sealed class SectionShell : UserControl
{
    readonly TextBlock title = new() { Style = (Style)Application.Current.Resources["SubtitleTextBlockStyle"], TextTrimming = TextTrimming.CharacterEllipsis, VerticalAlignment = VerticalAlignment.Center };
    readonly ContentPresenter headerRight = new() { VerticalAlignment = VerticalAlignment.Center };
    readonly ContentPresenter body = new() { HorizontalContentAlignment = HorizontalAlignment.Stretch };
    readonly Grid head = new() { ColumnSpacing = 8, Margin = new Thickness(0, 0, 0, 12) };
    readonly Grid root = new();

    public SectionShell()
    {
        head.ColumnDefinitions.Add(new ColumnDefinition());
        head.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        AutomationProperties.SetHeadingLevel(title, AutomationHeadingLevel.Level2);
        head.Children.Add(title);
        Grid.SetColumn(headerRight, 1);
        head.Children.Add(headerRight);
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        root.Children.Add(head);
        Grid.SetRow(body, 1);
        root.Children.Add(body);
        Content = root;
    }

    public string Title { get => title.Text; set { title.Text = value; head.Visibility = string.IsNullOrEmpty(value) && headerRight.Content == null ? Visibility.Collapsed : Visibility.Visible; } }
    public object? HeaderContent { get => headerRight.Content; set => headerRight.Content = value; }
    public object? Body { get => body.Content; set => body.Content = value; }
    // The tabbed SectionPage hides the title when the tab already names the section.
    public bool ShowTitle { get => title.Visibility == Visibility.Visible; set => title.Visibility = value ? Visibility.Visible : Visibility.Collapsed; }
    bool fill;
    public bool Fill
    {
        get => fill;
        set { fill = value; body.VerticalContentAlignment = value ? VerticalAlignment.Stretch : VerticalAlignment.Top; VerticalAlignment = value ? VerticalAlignment.Stretch : VerticalAlignment.Top; }
    }
}
