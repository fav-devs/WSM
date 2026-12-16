using CommunityToolkit.WinUI.Controls;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Navigation;
namespace WsmManager;

// A section that used to be a page: the host page tells it when it is on screen (what OnNavigatedTo/OnNavigatedFrom
// did), so polling timers run only while it shows.
public interface ISection
{
    void Shown();
    void Hidden();
}

// A page made of sections (NavMap.cs: Mac = Running + Desktop + Snapshots, ...). Two layouts:
// - stacked: one scrolling column, each section under its own subheading, with "jump to" links at the top;
//   every section is Shown while the page is.
// - tabs: a SelectorBar picks one section at a time (the Apps grid scrolls by itself and needs the whole height);
//   only the picked section is Shown.
// ShowSection(key) is how deep links (old page tags, --page, search) land on the right part.
// Each host page (Pages/<Tag>Page.xaml) has a XAML file with this class as its root, though the page is built in
// code: Frame.Navigate creates pages through the XAML type information, which knows only types that appear in XAML,
// so a code-only page (and a base it cannot create) crashes Navigate natively. Hence also not abstract.
public class SectionPage : Page
{
    public sealed record Section(string Key, string Label, FrameworkElement View);

    readonly PageShell shell = new();
    readonly List<Section> sections = new();
    readonly Dictionary<string, FrameworkElement> tabViews = new();
    readonly ContentPresenter tabContent = new() { HorizontalContentAlignment = HorizontalAlignment.Stretch, VerticalContentAlignment = VerticalAlignment.Stretch };
    SelectorBar? bar;
    bool tabs, onScreen;
    Section? current;
    string? pendingKey;
    AutoSuggestBox? search;

    public SectionPage() { }

    public string Title => shell.Title;
    public IReadOnlyList<Section> Sections => sections;
    public string? CurrentSection => current?.Key;

    // Called once from the subclass constructor.
    protected void Build(string title, bool useTabs, bool searchable, params Section[] list)
    {
        Content = shell;
        shell.Title = title;
        tabs = useTabs;
        sections.AddRange(list);
        if (tabs)
        {
            shell.Scrolls = false;
            bar = new SelectorBar { Margin = new Thickness(-12, -8, 0, 12) };
            foreach (var s in sections) bar.Items.Add(new SelectorBarItem { Text = s.Label, Tag = s.Key });
            bar.SelectionChanged += (_, _) => { if (bar.SelectedItem?.Tag is string k) Select(k); };
            var g = new Grid();
            g.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
            g.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
            g.Children.Add(bar);
            Grid.SetRow(tabContent, 1);
            g.Children.Add(tabContent);
            shell.Body = g;
        }
        else
        {
            var column = new StackPanel { Spacing = 40 };
            if (sections.Count > 1)
            {
                var jump = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 4, Margin = new Thickness(-12, -12, 0, -24) };
                foreach (var s in sections)
                {
                    var b = new HyperlinkButton { Content = s.Label, Tag = s.Key };
                    b.Click += (_, _) => ShowSection(s.Key);
                    jump.Children.Add(b);
                }
                column.Children.Add(jump);
            }
            foreach (var s in sections) column.Children.Add(s.View);
            shell.Body = column;
            // A section made to fill the window (the wsm.toml editor) gets the window's height here, where the
            // column is as tall as its content: it would otherwise start at its minimum and grow with its text.
            var fills = sections.Where(s => IsFill(s.View)).Select(s => s.View).ToList();
            if (fills.Count > 0)
                SizeChanged += (_, e) => { foreach (var v in fills) v.Height = Math.Max(420, e.NewSize.Height - 120); };
        }
        if (searchable)
        {
            search = new AutoSuggestBox { Width = 260, PlaceholderText = $"Search {title.ToLowerInvariant()}", QueryIcon = new SymbolIcon(Symbol.Find) };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(search, $"Search {title}");
            search.TextChanged += Search_TextChanged;
            search.SuggestionChosen += (s, e) => Reveal(e.SelectedItem as string);
            search.QuerySubmitted += (s, e) => Reveal(e.ChosenSuggestion as string ?? Hits(e.QueryText).FirstOrDefault().Label);
            shell.HeaderContent = search;
        }
    }

    public T? Find<T>() where T : class => sections.Select(s => s.View).OfType<T>().FirstOrDefault();

    // Brings a section into view (stacked) or picks its tab. Safe before the page is laid out.
    public void ShowSection(string? key)
    {
        if (string.IsNullOrEmpty(key) || sections.All(s => s.Key != key)) return;
        if (tabs) { if (onScreen) Select(key); else pendingKey = key; return; }
        var view = sections.First(s => s.Key == key).View;
        current = sections.First(s => s.Key == key);
        void Scroll() => DispatcherQueue.TryEnqueue(Microsoft.UI.Dispatching.DispatcherQueuePriority.Low,
            () => view.StartBringIntoView(new BringIntoViewOptions { VerticalAlignmentRatio = 0, AnimationDesired = IsLoaded }));
        if (view.IsLoaded) Scroll();
        else { RoutedEventHandler? h = null; h = (_, _) => { view.Loaded -= h; Scroll(); }; view.Loaded += h; }
    }

    protected override void OnNavigatedTo(NavigationEventArgs e)
    {
        base.OnNavigatedTo(e);
        onScreen = true;
        if (tabs)
        {
            var key = pendingKey ?? sections[0].Key;
            pendingKey = null;
            Select(key);
        }
        else foreach (var s in sections) (s.View as ISection)?.Shown();
    }

    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        base.OnNavigatedFrom(e);
        onScreen = false;
        if (tabs) (current?.View as ISection)?.Hidden();
        else foreach (var s in sections) (s.View as ISection)?.Hidden();
    }

    void Select(string key)
    {
        var next = sections.First(s => s.Key == key);
        if (bar != null && (bar.SelectedItem?.Tag as string) != key)
        {
            bar.SelectedItem = bar.Items.First(i => (string)i.Tag == key);   // raises SelectionChanged -> Select again
            return;
        }
        if (current == next && tabContent.Content != null) return;
        (current?.View as ISection)?.Hidden();
        current = next;
        if (!tabViews.TryGetValue(key, out var shown))
        {
            // A section that does not scroll by itself gets a ScrollViewer of its own in a tab.
            shown = IsFill(next.View)
                ? next.View
                : new ScrollViewer { Content = next.View, HorizontalScrollMode = ScrollMode.Disabled, VerticalScrollBarVisibility = ScrollBarVisibility.Auto, Padding = new Thickness(0, 0, 0, 40) };
            tabViews[key] = shown;
        }
        tabContent.Content = shown;
        if (onScreen) (next.View as ISection)?.Shown();
    }

    static bool IsFill(FrameworkElement v) => v is SectionShell { Fill: true } || (v as UserControl)?.Content is SectionShell { Fill: true };

    // ---------- search within the page (Settings) ----------
    // Every SettingsCard / SettingsExpander header of every section, and the cards inside expanders.
    List<(string Label, FrameworkElement Card, SettingsExpander? Parent)> Index()
    {
        var list = new List<(string, FrameworkElement, SettingsExpander?)>();
        void Walk(DependencyObject o)
        {
            if (o is SettingsExpander x)
            {
                if (x.Header is string h) list.Add((h, x, null));
                if (x.Items != null)
                    foreach (var it in x.Items) if (it is SettingsCard c && c.Header is string ch) list.Add((ch, c, x));
            }
            else if (o is SettingsCard c && c.Header is string h && !list.Any(l => l.Item2 == c)) list.Add((h, c, null));
            for (int i = 0; i < VisualTreeHelper.GetChildrenCount(o); i++) Walk(VisualTreeHelper.GetChild(o, i));
        }
        foreach (var s in sections) Walk(s.View);
        return list;
    }
    List<(string Label, FrameworkElement Card, SettingsExpander? Parent)> Hits(string q)
    {
        q = q.Trim();
        if (q.Length == 0) return new();
        return Index().Where(i => i.Label.Contains(q, StringComparison.OrdinalIgnoreCase))
                      .GroupBy(i => i.Label).Select(g => g.First()).Take(12).ToList();
    }
    void Search_TextChanged(AutoSuggestBox s, AutoSuggestBoxTextChangedEventArgs e)
    {
        if (e.Reason != AutoSuggestionBoxTextChangeReason.UserInput) return;
        s.ItemsSource = Hits(s.Text).Select(h => h.Label).ToList();
    }
    void Reveal(string? label)
    {
        if (string.IsNullOrEmpty(label)) return;
        var hit = Index().FirstOrDefault(i => i.Label == label);
        if (hit.Card == null) return;
        if (hit.Parent != null) hit.Parent.IsExpanded = true;
        DispatcherQueue.TryEnqueue(Microsoft.UI.Dispatching.DispatcherQueuePriority.Low, () =>
        {
            hit.Card.StartBringIntoView(new BringIntoViewOptions { VerticalAlignmentRatio = 0.2, AnimationDesired = true });
            if (hit.Card is Control c) c.Focus(FocusState.Programmatic);
        });
        if (search != null) search.Text = "";
    }
}
