using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.ApplicationModel.DataTransfer;
namespace WsmManager;

public static class Ui
{
    static MainWindow Main => App.Main!;
    static readonly SemaphoreSlim dialogGate = new(1, 1);

    // A short message at the bottom of the window. Errors stay longer.
    public static void Toast(string message, InfoBarSeverity severity = InfoBarSeverity.Informational) => Main.ShowToast(message, severity);
    // A request that didn't work. Unanswered while WSM is starting (or didn't start): say nothing, the header chip and
    // the banner already show it and the lifecycle host is starting wsmd. Unanswered while it is up: it is busy with
    // another long request. Otherwise: what went wrong.
    public static void Fail(ApiResult r, string message)
    {
        if (r.Superseded) return;                                            // a newer value for the same setting followed
        if (r.Queued) { Toast("Saved. WSM is busy and applies it as soon as it answers.", InfoBarSeverity.Informational); return; }
        // What wsmd said (its error, or its HTTP status), not just "couldn't".
        if (!r.Offline) { Toast(message == r.Error ? message : SettingWriter.Describe(r, message.TrimEnd('.')), InfoBarSeverity.Error); return; }
        Lifecycle.Nudge();
        // Refused: wsmd just went away; the next poll shows "Starting WSM" and starts it. Timed out: it is busy.
        if (!r.Refused && Lifecycle.ServiceUp) Toast(LifeView.Waiting(Lifecycle.Service), InfoBarSeverity.Warning);
    }

    // Only one ContentDialog may be open at a time: later ones wait for earlier ones.
    public static async Task<ContentDialogResult> ShowDialog(ContentDialog d)
    {
        await dialogGate.WaitAsync();
        try
        {
            d.XamlRoot = Main.Content.XamlRoot;
            d.RequestedTheme = ((FrameworkElement)Main.Content).ActualTheme;
            d.Style ??= Application.Current.Resources["DefaultContentDialogStyle"] as Style;
            return await d.ShowAsync();
        }
        finally { dialogGate.Release(); }
    }

    public static async Task<bool> Confirm(string title, string text, string ok = "OK", bool destructive = false)
    {
        var d = new ContentDialog
        {
            Title = title,
            Content = new TextBlock { Text = text, TextWrapping = TextWrapping.Wrap },
            PrimaryButtonText = ok,
            CloseButtonText = "Cancel",
            DefaultButton = destructive ? ContentDialogButton.Close : ContentDialogButton.Primary,
        };
        return await ShowDialog(d) == ContentDialogResult.Primary;
    }

    public static void Copy(string text, string message = "Copied.")
    {
        try
        {
            var p = new DataPackage(); p.SetText(text);
            Clipboard.SetContent(p); Clipboard.Flush();
            Toast(message, InfoBarSeverity.Success);
        }
        catch { Toast("Couldn't copy. Select the text and press Ctrl+C.", InfoBarSeverity.Error); }
    }

    public static string ProfileText(System.Text.Json.Nodes.JsonNode? s) =>
        s == null ? "–" : $"{Fmt.GbMib(s.I("memory_mib"))}, {s.I("cpus")} CPUs";
}
