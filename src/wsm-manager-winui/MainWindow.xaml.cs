using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using WsmManager.Pages;
namespace WsmManager;
public sealed partial class MainWindow : Window
{
    static readonly (string Tag, string Title, Type Page)[] Pages =
    {
        ("Library", "Apps", typeof(LibraryPage)), ("Desktop", "Desktop", typeof(DesktopPage)), ("Files", "Files", typeof(FilesPage)),
        ("Performance", "Performance", typeof(PerformancePage)), ("Settings", "Settings", typeof(SettingsPage)),
    };
    public MainWindow()
    {
        InitializeComponent();
        Title = "WSM Manager";
        SystemBackdrop = new MicaBackdrop();
        ExtendsContentIntoTitleBar = true;
        SetTitleBar(TitleBar);
        AppWindow.Resize(new Windows.Graphics.SizeInt32(1100, 720));
        Nav.SelectedItem = Nav.MenuItems[0];
    }
    void Nav_SelectionChanged(NavigationView s, NavigationViewSelectionChangedEventArgs e)
    {
        if (e.SelectedItem is NavigationViewItem i && i.Tag is string t) Go(t);
    }
    void Go(string tag) { var p = Pages.First(x => x.Tag == tag); if (PageFrame.CurrentSourcePageType != p.Page) PageFrame.Navigate(p.Page); }
    void Search_TextChanged(AutoSuggestBox s, AutoSuggestBoxTextChangedEventArgs e)
    {
        if (e.Reason != AutoSuggestionBoxTextChangeReason.UserInput) return;
        s.ItemsSource = Pages.Where(p => p.Title.Contains(s.Text, StringComparison.OrdinalIgnoreCase)).Select(p => p.Title).ToList();
    }
    void Search_SuggestionChosen(AutoSuggestBox s, AutoSuggestBoxSuggestionChosenEventArgs e)
    {
        var p = Pages.FirstOrDefault(x => x.Title == (string)e.SelectedItem);
        if (p.Tag == null) return;
        foreach (var o in Nav.MenuItems.Concat(Nav.FooterMenuItems)) if (o is NavigationViewItem n && (string?)n.Tag == p.Tag) Nav.SelectedItem = n;
    }
}
