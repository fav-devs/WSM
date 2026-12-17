using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
namespace WsmManager.Sections;

// Settings > macOS 27: start the build and follow its step (GET/POST /api/macos27/build; docs/macos27.md). Polls every
// 10 s while shown. Removing macOS 26 stays in `wsm macos27 remove-26 --yes` on purpose: it cannot be undone.
public sealed partial class Macos27Section : UserControl, ISection
{
    readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(10) };

    public Macos27Section()
    {
        InitializeComponent();
        _timer.Tick += async (_, _) => await Refresh();
    }

    public async void Shown() { _timer.Start(); await Refresh(); }
    public void Hidden() => _timer.Stop();

    async Task Refresh()
    {
        var r = await Api.Get("/api/macos27/build");
        if (!r.Fresh) return;
        var s = r.Json;
        string state = s.S("state") ?? "";
        bool busy = s.B("busy");
        int index = s.I("index", -1), count = s.I("count");
        string label = s.S("label") is { Length: > 0 } l ? l : s.S("step") ?? "";
        bool started = busy || state.Length > 0;
        ProgressCard.Visibility = started ? Visibility.Visible : Visibility.Collapsed;
        BuildButton.IsEnabled = !busy && state != "done";
        BuildButton.Content = state == "failed" || (state == "running" && !busy) ? "Carry on" : "Build";
        StepBar.Value = state == "done" ? 100 : count > 0 && index >= 0 ? index * 100.0 / count : 0;
        StepBar.ShowError = state == "failed";
        string where = index >= 0 && count > 0 ? $"Step {index + 1} of {count}: {label}" : label;
        StepText.Text = state switch
        {
            "done" => "macOS 27 is built. It starts in place of macOS 26 from now on.",
            "failed" => $"Stopped. {where}",
            _ => where,
        };
        DetailText.Text = state == "failed" ? s.S("error") ?? "" : s.S("detail") ?? "";
    }

    async void License_Click(object s, RoutedEventArgs e) => await Api.Post("/api/macos27/license");

    async void Build_Click(object sender, RoutedEventArgs e)
    {
        if (!await Ui.Confirm("Build macOS 27?",
                "WSM builds macOS 27 next to macOS 26 inside the Mac, with Liberator's kit, which it downloads from its official " +
                "release. This takes hours and restarts macOS several times; WSM carries on by itself after a restart.\n\n" +
                "It needs GPU acceleration, about 100 GB free on the runtime's drive and 35 GB free inside macOS. macOS 26 stays " +
                "on the disk until you remove it. Make a restore point or a copy first if you want to go back.\n\n" +
                "Liberator is licensed under PolyForm Noncommercial 1.0.0 (License opens it). Building means you accept it.",
                "Accept and build"))
            return;
        BuildButton.IsEnabled = false;
        var r = await Api.Post("/api/macos27/build", "{\"confirm\":true,\"license\":true}");
        if (!r.Ok) Ui.Toast(r.Error ?? "The build didn't start.", InfoBarSeverity.Error);
        await Refresh();
    }
}
