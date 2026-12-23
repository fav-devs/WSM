using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using System.Text.Json.Nodes;
namespace WsmManager.Sections;

// Settings > macOS 27: start the build and follow its step (GET/POST /api/macos27/build; docs/macos27.md), choose which
// macOS starts (/api/macos27/switch) and bring 26's apps into 27 (/api/macos27/apps). Polls every 10 s while shown. Removing macOS 26 stays in `wsm macos27 remove-26 --yes` on purpose: it cannot be undone.
public sealed partial class Macos27Section : UserControl, ISection
{
    readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(10) };
    string _to = "26";            // what the switch button starts
    string _errorShown = "";      // the last job_error shown as a notice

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
        ShowSwitch(s, (await Api.Get("/api/macos27/status")).Json?["last"]);
        // A switch or a copy has its own card; the build's cards are about the build.
        bool otherJob = s.B("busy") && s.S("job") is "to26" or "to27" or "apps";
        string state = s.S("state") ?? "";
        bool busy = s.B("busy"), on26 = s.B("on26");
        int index = s.I("index", -1), count = s.I("count");
        string label = s.S("label") is { Length: > 0 } l ? l : s.S("step") ?? "";
        bool started = (busy && !otherJob) || state.Length > 0;
        ProgressCard.Visibility = started ? Visibility.Visible : Visibility.Collapsed;
        // With 27 parked on the disk (also after a rollback by hand) there is nothing to build: the switch starts it.
        BuildCard.Visibility = on26 && state != "failed" ? Visibility.Collapsed : Visibility.Visible;
        BuildButton.IsEnabled = !busy && state != "done";
        BuildButton.Content = state == "failed" || (state == "running" && !busy) ? "Carry on" : "Build";
        StepBar.Value = state == "done" ? 100 : count > 0 && index >= 0 ? index * 100.0 / count : 0;
        StepBar.ShowError = state == "failed";
        string where = index >= 0 && count > 0 ? $"Step {index + 1} of {count}: {label}" : label;
        StepText.Text = state switch
        {
            "done" => on26 ? "macOS 27 is built. This Mac starts macOS 26 for now." : "macOS 27 is built and starts in place of macOS 26.",
            "failed" => $"Stopped. {where}",
            _ => where,
        };
        DetailText.Text = state == "failed" ? $"{s.S("error")} {FailedHint(s.S("step") ?? "", on26)}" : otherJob ? "" : s.S("detail") ?? "";
    }

    static string FailedHint(string step, bool on26) =>
        (step is not ("firstboot" or "finish") ? "macOS 26 keeps working. " : on26 ? "" : "Go back to macOS 26 below to keep working meanwhile. ") +
        "Carry on tries again from this step.";

    // macOS 26 and 27 share the disk: this changes which one starts, and WSM checks that it did.
    void ShowSwitch(JsonNode? b, JsonNode? last)
    {
        bool busy = b.B("busy"), on26 = b.B("on26"), canGo26 = b.B("can_go_26"), has26 = last.B("has26");
        string job = b.S("job") ?? "", detail = b.S("detail") ?? "", error = b.S("job_error") ?? "";
        bool switching = busy && job is "to26" or "to27", copying = busy && job == "apps";
        bool is27 = last.B("macos27") && !on26;
        _to = switching ? job[2..] : on26 ? "27" : "26";

        SwitchCard.Visibility = switching || on26 || canGo26 || is27 ? Visibility.Visible : Visibility.Collapsed;
        SwitchCard.Header = _to == "26" ? "Go back to macOS 26" : "Switch to macOS 27";
        SwitchButton.Content = _to == "26" ? "Go back to 26" : "Switch to 27";
        SwitchButton.Visibility = !switching && (on26 || canGo26) ? Visibility.Visible : Visibility.Collapsed;
        SwitchButton.IsEnabled = !busy;
        string note = switching ? $"{(detail.Length > 0 ? detail : "Starting macOS")}… This takes a few minutes."
            : on26 ? "This Mac runs macOS 26. macOS 27, its apps and files are still on the disk."
            : canGo26 ? "Faster, and the one to use for Xcode. macOS 27, its apps and files stay, so you can switch again."
            : has26 ? "macOS 26 is on the disk, but its start-up files weren't kept, so WSM can't start it."
            : "macOS 26 was removed from this runtime. Going back needs a new installation of macOS 26.";
        SwitchCard.Description = !busy && error.Length > 0 ? $"{note} ({error})" : note;
        if (busy) _errorShown = "";
        else if (error.Length > 0 && error != _errorShown) { _errorShown = error; Ui.Toast(error, InfoBarSeverity.Error); }

        var apps = b?["apps"];
        AppsCard.Visibility = copying || canGo26 || (is27 && has26) ? Visibility.Visible : Visibility.Collapsed;
        AppsButton.Visibility = copying ? Visibility.Collapsed : Visibility.Visible;
        AppsButton.IsEnabled = !busy;
        AppsCard.Description = copying ? $"Bringing your apps from macOS 26{(detail.Length > 0 ? $": {detail}" : "")}…"
            : apps is null ? "WSM copies the apps you had in macOS 26, with their settings, once macOS 27 has started."
            : AppsResult(apps);
    }

    static string AppsResult(JsonNode apps)
    {
        if (apps.S("error") is { Length: > 0 } why) return $"The apps couldn't be copied: {why}";
        int brought = apps.I("brought");
        string noRoom = apps.S("no_room") ?? "", failed = apps.S("failed") ?? "";
        string text = brought == 0 && noRoom.Length == 0 && failed.Length == 0 ? "macOS 27 has all the apps you had in macOS 26."
            : (brought == 1 ? "1 app was" : $"{brought} apps were") + " copied into macOS 27. You may have to sign in to them again.";
        if (noRoom.Length > 0) text += $" Not enough space for: {noRoom}.";
        if (failed.Length > 0) text += $" Couldn't be copied: {failed}.";
        return text;
    }

    async void Switch_Click(object sender, RoutedEventArgs e)
    {
        string to = _to;
        bool yes = to == "26"
            ? await Ui.Confirm("Go back to macOS 26?",
                "macOS restarts, so save your work in Mac apps first. Your macOS 26 is as you left it: apps and files you added in " +
                "macOS 27 stay in macOS 27. Nothing is deleted, and you can switch again here.\n\n" +
                "If macOS 26 doesn't start, WSM goes back to macOS 27 by itself.", "Go back to 26")
            : await Ui.Confirm("Switch to macOS 27?",
                "macOS restarts, so save your work in Mac apps first. Nothing is deleted, and you can go back here.\n\n" +
                "macOS 27 uses one Mac display. If it doesn't start, WSM goes back to macOS 26 by itself.", "Switch to 27");
        if (!yes) return;
        SwitchButton.IsEnabled = false;
        var r = await Api.Post("/api/macos27/switch", $"{{\"confirm\":true,\"to\":\"{to}\"}}");
        if (!r.Ok) Ui.Toast(r.Error ?? "Couldn't switch macOS.", InfoBarSeverity.Error);
        await Refresh();
    }

    async void Apps_Click(object sender, RoutedEventArgs e)
    {
        AppsButton.IsEnabled = false;
        var r = await Api.Post("/api/macos27/apps");
        if (!r.Ok) Ui.Toast(r.Error ?? "Couldn't start copying the apps.", InfoBarSeverity.Error);
        await Refresh();
    }

    async void License_Click(object s, RoutedEventArgs e) => await Api.Post("/api/macos27/license");

    async void Build_Click(object sender, RoutedEventArgs e)
    {
        if (!await Ui.Confirm("Build macOS 27?",
                "WSM builds macOS 27 next to macOS 26 inside the Mac, with Liberator's kit, which it downloads from its official " +
                "release. This takes hours and restarts macOS several times; WSM carries on by itself after a restart.\n\n" +
                "It needs GPU acceleration, about 100 GB free on the runtime's drive and 35 GB free inside macOS. macOS 26 stays " +
                "on the disk until you remove it, and you can switch back to it here. Make a copy first all the same.\n\n" +
                "Liberator is licensed under PolyForm Noncommercial 1.0.0 (License opens it). Building means you accept it.",
                "Accept and build"))
            return;
        BuildButton.IsEnabled = false;
        var r = await Api.Post("/api/macos27/build", "{\"confirm\":true,\"license\":true}");
        if (!r.Ok) Ui.Toast(r.Error ?? "The build didn't start.", InfoBarSeverity.Error);
        await Refresh();
    }
}
