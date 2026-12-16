using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Media.Imaging;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.Graphics.Imaging;
using Windows.Storage.Streams;
namespace WsmManager;

// --screenshot <file.png>: waits until the page shown at startup has loaded its data, saves the window's content
// as a PNG, writes what was shown to <file.png>.page.txt ("Setup", "Mac", "Mac/snapshots") and exits. Used by
// scripts/smoke-winui.ps1 for a page-by-page check. Exit codes: 0 saved; 2 unknown page; 3 the app failed (reason in
// <file.png>.error.txt; a section or navigation that failed but was caught still gets its picture, then 3); 4 the
// picture couldn't be made or saved. <file.png>.progress.txt has the run's steps (Diag): after a native crash, which
// leaves no error file, its last line says which page or section was being made.
public static class Shot
{
    public static async Task TakeAsync(MainWindow w, string path)
    {
        try
        {
            if (App.Options.Page != null && StartOptions.PageTag(App.Options.Page) == null)
            {
                Fail($"Unknown page \"{App.Options.Page}\". Pages: Setup, {string.Join(", ", MainWindow.PageList.Select(p => p.Tag))}; "
                     + $"former pages: {string.Join(", ", NavMap.Moved.Select(m => m.OldTag))}; or Page/section, e.g. Mac/desktop.", 2);
                return;
            }
            // Pages ask wsmd for their data when they are shown; the slowest calls (host, apps) answer within a few
            // seconds. Wait for the window to settle, then a little longer for the requests.
            await Task.Delay(TimeSpan.FromSeconds(6));
            var root = (FrameworkElement)w.Content;
            var rtb = new RenderTargetBitmap();
            await rtb.RenderAsync(root);
            var pixels = await rtb.GetPixelsAsync();
            if (rtb.PixelWidth == 0 || rtb.PixelHeight == 0) { Fail("The window had nothing to draw.", 4); return; }
            using var stream = new InMemoryRandomAccessStream();
            var enc = await BitmapEncoder.CreateAsync(BitmapEncoder.PngEncoderId, stream);
            var dpi = 96.0 * (root.XamlRoot?.RasterizationScale ?? 1.0);
            enc.SetPixelData(BitmapPixelFormat.Bgra8, BitmapAlphaMode.Premultiplied, (uint)rtb.PixelWidth, (uint)rtb.PixelHeight, dpi, dpi,
                pixels.ToArray());
            await enc.FlushAsync();
            var bytes = new byte[stream.Size];
            using (var reader = new DataReader(stream.GetInputStreamAt(0)))
            {
                await reader.LoadAsync((uint)stream.Size);
                reader.ReadBytes(bytes);
            }
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            await File.WriteAllBytesAsync(path, bytes);
            // What was shown: "Setup", a page tag, or "Tag/section" when a section was asked for ("Mac/snapshots").
            File.WriteAllText(path + ".page.txt", App.Main?.CurrentTag is { Length: > 0 } t
                ? (App.Main.CurrentPage as SectionPage)?.CurrentSection is { } sec ? $"{t}/{sec}" : t
                : "Setup");
            if (Diag.Errors.Count > 0) { Fail(string.Join("\n\n", Diag.Errors), 3); return; }
            Environment.Exit(0);
        }
        catch (Exception e) { Fail($"Screenshot failed: {e}", 4); }
    }

    public static void Fail(string reason, int code = 3)
    {
        if (Diag.Last is { } last) reason += $"\n\nLast step: {last}";
        try { var p = App.Options.Screenshot; if (p != null) { Directory.CreateDirectory(Path.GetDirectoryName(p)!); File.WriteAllText(p + ".error.txt", reason); } } catch { }
        Environment.Exit(code);
    }
}
