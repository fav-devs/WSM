using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using Microsoft.UI.Input;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Navigation;
using Windows.System;
using Windows.UI.Core;
namespace WsmManager.Pages;

// Mac desktop settings. Every change goes through Desk.ChooseAsync, which keeps the whole configuration and sends all of it:
// wsmd resets any field a POST /api/desktop leaves out.
public sealed partial class DesktopPage : Page
{
    static readonly Dictionary<string, string> ScaleNotes = new()
    {
        ["fit"] = "Bars where the shapes differ.",
        ["fill"] = "Crops the edges.",
        ["integer"] = "Sharp pixels, with a border.",
        ["native"] = "Crops a desktop larger than the window.",
    };
    bool rendering, capturing, sessionBusy, sessionRefreshing;
    int monitorCount = -1;
    JsonNode? session;
    bool? sessionAvailable;
    readonly DispatcherTimer pwTimer = new() { Interval = TimeSpan.FromSeconds(30) };

    public DesktopPage()
    {
        InitializeComponent();
        pwTimer.Tick += (_, _) => HidePassword();
    }
    protected override void OnNavigatedTo(NavigationEventArgs e)
    {
        Desk.Changed += Render; Wsm.Changed += OnRuntime; Profiles.Changed += Render;
        Render();
        _ = Desk.RefreshAsync();
        _ = RefreshSession();
    }
    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        Desk.Changed -= Render; Wsm.Changed -= OnRuntime; Profiles.Changed -= Render;
        if (capturing) EndCapture();
        HidePassword();
    }
    void OnRuntime() { Render(); _ = RefreshSession(); }

    static void Select(ComboBox box, string tag)
    {
        foreach (var o in box.Items) if (o is ComboBoxItem i && (string?)i.Tag == tag) { box.SelectedItem = i; return; }
    }
    static string? TagOf(ComboBox box) => (box.SelectedItem as ComboBoxItem)?.Tag as string;

    void Render()
    {
        rendering = true;
        try
        {
            var off = Desk.Available == false;
            var blocked = off || Wsm.Blocked;
            var on = Desk.Active;
            var d = Desk.State;
            var c = Desk.Cfg;
            Unavailable.IsOpen = off;
            // macOS off or asleep: opening starts it first (Desk.OpenAsync) and the button says so meanwhile.
            ToggleButton.Content = Desk.StartingMac ? LifeView.OpeningNote(Lifecycle.Service, Lifecycle.Mac) : on ? "Back to app windows" : "Open Mac desktop";
            ToggleButton.IsEnabled = !blocked && Profiles.JobText == null && !Desk.StartingMac;
            foreach (var ctl in new Control[] { MonitorBox, ScaleBox, StyleBox, FilterBox, CursorSwitch, MatchSwitch, CmdSwitch, CaptureSwitch, HotkeyChange, HotkeyOff }) ctl.IsEnabled = !blocked;
            PendingNote.Visibility = on || blocked ? Visibility.Collapsed : Visibility.Visible;

            if (d == null)
            {
                StateBadge.Set(off ? "Not available" : Profiles.JobText != null ? "Restarting" : "Checking", off ? "bad" : Profiles.JobText != null ? "busy" : "neutral");
                WhereBadge.Visibility = Visibility.Collapsed;
                GuestText.Text = ClientText.Text = KeysText.Text = "–";
            }
            else
            {
                if (Profiles.JobText != null) StateBadge.Set("Restarting", "busy");
                else StateBadge.Set(on ? "Open" : "Closed", on ? "good" : "neutral", on ? "\uE7F4" : "\uE737");
                ToolTipService.SetToolTip(StateBadge, Profiles.JobText);
                WhereBadge.Text = $"Monitor {d.I("monitor") + 1}";
                WhereBadge.Visibility = on ? Visibility.Visible : Visibility.Collapsed;
                GuestText.Text = on ? Fmt.Res(d.S("source")) : "–";
                ClientText.Text = on ? Fmt.Res(d.S("client")) : "–";
                KeysText.Text = on ? (d.B("keys_captured") ? "Sent to the Mac" : "Released to Windows") : "–";

                var monitors = Math.Max(1, d.I("monitors", 1));
                if (monitors != monitorCount)
                {
                    monitorCount = monitors;
                    MonitorBox.Items.Clear();
                    MonitorBox.Items.Add(new ComboBoxItem { Content = "Monitor under the pointer", Tag = "" });
                    for (int i = 0; i < monitors; ++i) MonitorBox.Items.Add(new ComboBoxItem { Content = $"Monitor {i + 1}", Tag = i.ToString() });
                }
                if (!capturing) HotkeyText.Text = d.S("hotkey") is { Length: > 0 } hk ? hk : "Off";
                HotkeyOff.Visibility = string.IsNullOrEmpty(d.S("hotkey")) ? Visibility.Collapsed : Visibility.Visible;
                var hs = d.S("hotkey_status") ?? "ok";
                HotkeyCard.Note(hs is "ok" or "off" ? null : $"Not active: {hs}");
            }
            if (MonitorBox.Items.Count == 0) MonitorBox.Items.Add(new ComboBoxItem { Content = "Monitor under the pointer", Tag = "" });
            Select(MonitorBox, c.Monitor is { } m && m < Math.Max(1, monitorCount) ? m.ToString() : "");
            Select(ScaleBox, c.Scale);
            ScaleCard.Note(ScaleNotes.GetValueOrDefault(c.Scale));
            Preview.Set(c.Scale, c.Borderless, on);
            Select(StyleBox, c.Borderless ? "borderless" : "window");
            Select(FilterBox, c.Filter);
            CursorSwitch.IsOn = c.GuestCursor;
            MatchSwitch.IsOn = c.MatchResolution;
            CmdSwitch.IsOn = c.Modifiers == "windows";
            CaptureSwitch.IsOn = c.CaptureKeys;
            RenderSession();
        }
        finally { rendering = false; }
    }

    // ---------- display and keyboard choices ----------
    async Task Choose(Action<DeskConfig> change) { if (!rendering) await Desk.ChooseAsync(change); }
    async void Toggle_Click(object s, RoutedEventArgs e) { ToggleButton.IsEnabled = false; await Desk.ToggleAsync(); Render(); }
    async void Monitor_Changed(object s, SelectionChangedEventArgs e) => await Choose(c => c.Monitor = int.TryParse(TagOf(MonitorBox), out var m) ? m : null);
    async void Scale_Changed(object s, SelectionChangedEventArgs e) { if (TagOf(ScaleBox) is { } v) await Choose(c => c.Scale = v); }
    async void Style_Changed(object s, SelectionChangedEventArgs e) { if (TagOf(StyleBox) is { } v) await Choose(c => c.Borderless = v == "borderless"); }
    async void Filter_Changed(object s, SelectionChangedEventArgs e) { if (TagOf(FilterBox) is { } v) await Choose(c => c.Filter = v); }
    async void Cursor_Toggled(object s, RoutedEventArgs e) => await Choose(c => c.GuestCursor = CursorSwitch.IsOn);
    async void Match_Toggled(object s, RoutedEventArgs e) => await Choose(c => c.MatchResolution = MatchSwitch.IsOn);
    async void Cmd_Toggled(object s, RoutedEventArgs e) => await Choose(c => c.Modifiers = CmdSwitch.IsOn ? "windows" : "mac");
    async void Capture_Toggled(object s, RoutedEventArgs e) => await Choose(c => c.CaptureKeys = CaptureSwitch.IsOn);

    // ---------- shortcut capture: press Change, then the new combination. wsmd takes a letter, a digit or F1-F24 with a modifier. ----------
    void ShowHotkeyMsg(string text) { HotkeyMsg.Text = text; HotkeyMsg.Visibility = Visibility.Visible; }
    void HotkeyChange_Click(object s, RoutedEventArgs e)
    {
        if (capturing) { EndCapture(); return; }
        capturing = true;
        HotkeyChange.Content = "Cancel";
        HotkeyText.Text = "Press keys";
        ShowHotkeyMsg("Press the new shortcut, including Ctrl, Alt, Shift or Win. Esc cancels.");
        HotkeyChange.Focus(FocusState.Programmatic);
    }
    void EndCapture()
    {
        capturing = false;
        HotkeyChange.Content = "Change";
        HotkeyMsg.Visibility = Visibility.Collapsed;
        Render();
    }
    static bool Down(VirtualKey k) => InputKeyboardSource.GetKeyStateForCurrentThread(k).HasFlag(CoreVirtualKeyStates.Down);
    static string? KeyName(VirtualKey k)
    {
        int v = (int)k;
        if (v is >= 'A' and <= 'Z' or >= '0' and <= '9') return ((char)v).ToString();
        if (k is >= VirtualKey.NumberPad0 and <= VirtualKey.NumberPad9) return ((char)('0' + (k - VirtualKey.NumberPad0))).ToString();
        if (k is >= VirtualKey.F1 and <= VirtualKey.F24) return "F" + (k - VirtualKey.F1 + 1);
        return null;
    }
    async void HotkeyChange_PreviewKeyDown(object s, KeyRoutedEventArgs e)
    {
        if (!capturing) return;
        e.Handled = true;
        var k = e.Key;
        if (k is VirtualKey.Control or VirtualKey.LeftControl or VirtualKey.RightControl or VirtualKey.Menu or VirtualKey.LeftMenu or VirtualKey.RightMenu
            or VirtualKey.Shift or VirtualKey.LeftShift or VirtualKey.RightShift or VirtualKey.LeftWindows or VirtualKey.RightWindows) return;
        if (k == VirtualKey.Escape) { EndCapture(); return; }
        bool ctrl = Down(VirtualKey.Control), alt = Down(VirtualKey.Menu), shift = Down(VirtualKey.Shift), win = Down(VirtualKey.LeftWindows) || Down(VirtualKey.RightWindows);
        if (!(ctrl || alt || shift || win)) { ShowHotkeyMsg("Include Ctrl, Alt, Shift or Win."); return; }
        if (KeyName(k) is not { } name) { ShowHotkeyMsg("Use a letter, a digit or F1 to F24 with Ctrl, Alt, Shift or Win."); return; }
        var combo = string.Join("+", new[] { ctrl ? "Ctrl" : null, alt ? "Alt" : null, shift ? "Shift" : null, win ? "Win" : null, name }.Where(x => x != null));
        capturing = false;                         // ignore keys while the request runs
        if (await PostHotkey(combo, $"Shortcut set to {combo}."))
        {
            EndCapture();
            await Desk.RefreshAsync();
        }
        else { capturing = true; HotkeyText.Text = "Press keys"; }
    }
    async Task<bool> PostHotkey(string value, string okMessage)
    {
        var r = await Api.Post("/api/settings/desktop-hotkey", value);
        if (r.Offline) { Lifecycle.Nudge(); return false; }
        if (!r.Ok) { ShowHotkeyMsg(r.Error ?? "That shortcut can't be used."); return false; }
        Ui.Toast(okMessage);
        return true;
    }
    async void HotkeyOff_Click(object s, RoutedEventArgs e)
    {
        if (capturing) EndCapture();
        if (await PostHotkey("", "Shortcut turned off.")) await Desk.RefreshAsync();
    }

    // ---------- macOS full session (GET /api/session, POST /api/session/{start,stop,show,settings,shortcut}) ----------
    static readonly Dictionary<string, string> SessionBusyText = new()
    {
        ["starting_vm"] = "Starting macOS", ["preparing_account"] = "Preparing the account", ["leaving_rootless"] = "Closing the app-window session",
        ["signing_in"] = "Signing in", ["stopping"] = "Signing out", ["returning_rootless"] = "Going back to app windows",
    };
    static readonly string[] Reserved = { "wsm", "root", "admin", "daemon", "nobody", "guest", "shared", "sudo", "staff", "wheel", "system", "operator", "ftp", "mail", "www", "sshd", "wsmd" };
    static string AccountProblem(string v)
    {
        if (!Regex.IsMatch(v, "^[a-z][a-z0-9_]{0,30}$")) return "Use 1 to 31 lowercase letters, digits or _, starting with a letter.";
        if (Reserved.Contains(v)) return v == "wsm" ? "wsm is the app-window account. Pick another name." : "That name is reserved by macOS.";
        return "";
    }
    sealed record SessionAnswer(JsonNode? Json, bool RestartRequired, JsonNode? From, JsonNode? To, string? Error);
    async Task<SessionAnswer?> SessionCall(string path, string? body = null)
    {
        var r = body == null ? await Api.Get(path) : await Api.Post(path, body, Api.Slow);
        if (r.Offline) return null;
        if (r.Status is 404 or 405 or 501) { sessionAvailable = false; return null; }
        sessionAvailable = true;
        var j = r.Json;
        if (j.S("error") == "restart_required") return new(j, true, j.N("from"), j.N("to"), null);
        if (r.Status >= 400 || j.Bn("ok") == false) return new(j, false, null, null, j.S("error") ?? "That didn't work.");
        return new(j, false, null, null, null);
    }
    async Task RefreshSession()
    {
        if (sessionRefreshing || sessionAvailable == false) return;
        sessionRefreshing = true;
        try
        {
            var a = await SessionCall("/api/session");
            if (a?.Json.S("state") != null) session = a.Json;
            rendering = true;
            try { RenderSession(); } finally { rendering = false; }
        }
        finally { sessionRefreshing = false; }
    }
    void RenderSession()
    {
        bool show = sessionAvailable != false && session != null;
        SessionSection.Visibility = SessionHeaderButton.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
        if (!show) return;
        var st = session.S("state") ?? "";
        var S = session.N("settings");
        bool busy = session.B("busy"), active = st == "active", login = st == "login_screen", running = active || login || st == "signing_in";
        bool open = session.B("desktop_open");
        SessionCard.Header = busy ? $"{SessionBusyText.GetValueOrDefault(st, "Working")}…" : active ? "Full session is running" : login ? "Waiting at the macOS login window"
            : st == "failed" ? "Full session didn't start" : "Full session is off";
        SessionCard.Note(busy ? null
            : active ? (open ? "Ctrl+Alt+M hides it; the session keeps running." : null)
            : login ? (S.S("sign_in") == "auto" ? session.S("note") : $"Sign in as {S.S("account")} with the password below.")
            : null);
        SessionStart.Visibility = running && open ? Visibility.Collapsed : Visibility.Visible;
        SessionStart.Content = running ? "Show screen" : "Start full session";
        SessionStart.IsEnabled = !busy && !Wsm.Blocked;
        SessionStop.Visibility = running ? Visibility.Visible : Visibility.Collapsed;
        SessionStop.IsEnabled = !busy;
        SessionHeaderText.Text = running ? (open ? "Full session" : "Show full session") : "macOS full session";
        SessionHeaderButton.IsEnabled = !busy && !Wsm.Blocked;
        SessionErrorCard.Visibility = st == "failed" && session.S("error") is { Length: > 0 } ? Visibility.Visible : Visibility.Collapsed;
        SessionError.Text = session.S("error") ?? "";
        bool locked = busy || running;                                  // the account can't change while it is in use
        if (!sessionBusy)
        {
            if (SessionAccount.FocusState == FocusState.Unfocused) SessionAccount.Text = S.S("account") ?? "";
            Select(SessionSignIn, S.S("sign_in") ?? "login_window");
            SessionAdmin.IsOn = S.B("admin"); SessionRegion.IsOn = S.B("match_windows_region");
            SessionTz.IsOn = S.B("set_time_zone"); SessionForce.IsOn = S.B("force_logout");
            SessionLnk.IsOn = session.B("shortcut");
        }
        SessionAccount.IsEnabled = !locked; SessionAdmin.IsEnabled = !locked; SessionSignIn.IsEnabled = !busy;
        bool saved = session.B("password_saved");
        SessionPwShow.IsEnabled = saved && Bridge.Available;
        SessionPwCard.Note(!Bridge.Available && saved ? "Can't be shown: wsm_manager_bridge.dll is missing."
            : saved ? null : "Made for you the first time the session starts.");
    }
    async Task SessionSave(JsonObject patch, string? okMessage = null)
    {
        sessionBusy = true;
        var a = await SessionCall("/api/session/settings", Api.Text(patch));
        sessionBusy = false;
        if (a == null || a.Error != null) Ui.Toast(a?.Error ?? "Couldn't save that.", InfoBarSeverity.Error);
        else if (okMessage != null) Ui.Toast(okMessage);
        await RefreshSession();
    }
    async Task SessionStartAsync(bool restart)
    {
        var a = await SessionCall("/api/session/start", restart ? "{\"restart_for_profile\":true}" : "{}");
        if (a is { RestartRequired: true })
        {
            if (await Ui.Confirm("Restart macOS with more resources?", $"Open Mac apps will close. ({Ui.ProfileText(a.From)} → {Ui.ProfileText(a.To)})", "Restart and start"))
                await SessionStartAsync(true);
            return;
        }
        if (a == null || a.Error != null) Ui.Toast(a?.Error ?? "The full session couldn't start.", InfoBarSeverity.Error);
        await RefreshSession();
    }
    // Command palette: "Start or show macOS full session". The page may have just opened: wait for the session state.
    public async Task StartOrShowSessionAsync()
    {
        for (int i = 0; i < 20 && session == null && sessionAvailable != false; ++i) { await RefreshSession(); if (session == null) await Task.Delay(150); }
        if (sessionAvailable == false) { Ui.Toast("This version of WSM has no full session.", InfoBarSeverity.Warning); return; }
        if (session == null || session.B("busy")) return;
        SessionPrimary_Click(this, new RoutedEventArgs());
    }
    async void SessionPrimary_Click(object s, RoutedEventArgs e)
    {
        if (session == null) return;
        if (session.S("state") is "active" or "login_screen" or "signing_in")
        {
            var a = await SessionCall("/api/session/show", "{}");
            if (a == null || a.Error != null) Ui.Toast(a?.Error ?? "The screen couldn't be opened.", InfoBarSeverity.Error);
            await RefreshSession();
            return;
        }
        await SessionStartAsync(false);
    }
    async void SessionStop_Click(object s, RoutedEventArgs e)
    {
        if (!await Ui.Confirm("Sign out of the full session?", "Apps in the full session close. App windows come back.", "Sign out")) return;
        var a = await SessionCall("/api/session/stop", "{}");
        if (a == null || a.Error != null) Ui.Toast(a?.Error ?? "It couldn't be stopped.", InfoBarSeverity.Error);
        await RefreshSession();
    }
    async void SessionSignIn_Changed(object s, SelectionChangedEventArgs e)
    {
        if (rendering || TagOf(SessionSignIn) is not { } v) return;
        await SessionSave(new JsonObject { ["sign_in"] = v });
    }
    async void SessionSwitch_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering || s is not ToggleSwitch { Tag: string key } t) return;
        await SessionSave(new JsonObject { [key] = t.IsOn });
    }
    async void SessionLnk_Toggled(object s, RoutedEventArgs e)
    {
        if (rendering) return;
        await SessionCall("/api/session/shortcut", SessionLnk.IsOn ? "true" : "false");
        await RefreshSession();
    }
    async void SessionAccount_Commit(object s, RoutedEventArgs e) => await CommitAccount();
    async void SessionAccount_KeyDown(object s, KeyRoutedEventArgs e) { if (e.Key == VirtualKey.Enter) { e.Handled = true; await CommitAccount(); } }
    async Task CommitAccount()
    {
        var v = SessionAccount.Text.Trim().ToLowerInvariant();
        var problem = AccountProblem(v);
        SessionAccountMsg.Text = problem;
        SessionAccountMsg.Visibility = problem.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        if (problem.Length > 0 || session == null || v == session.N("settings").S("account")) return;
        await SessionSave(new JsonObject { ["account"] = v }, "Account name saved.");
    }
    // The password never travels through wsmd's HTTP API: it is read from this PC by wsm_manager_bridge.dll, like the launcher did.
    async void SessionPwShow_Click(object s, RoutedEventArgs e)
    {
        if (SessionPw.Text.Length > 0) { HidePassword(); return; }
        SessionPwShow.IsEnabled = false;
        var r = await Bridge.GetFullSessionPassword();
        SessionPwShow.IsEnabled = true;
        if (!r.Ok) { Ui.Toast(r.Value.Length > 0 ? r.Value : "The password isn't available.", InfoBarSeverity.Error); return; }
        SessionPw.Text = r.Value;
        SessionPwCopy.Visibility = Visibility.Visible;
        SessionPwShow.Content = "Hide";
        pwTimer.Stop(); pwTimer.Start();                                // never left on screen
    }
    void SessionPwCopy_Click(object s, RoutedEventArgs e) => Ui.Copy(SessionPw.Text, "Password copied.");
    void HidePassword()
    {
        pwTimer.Stop();
        SessionPw.Text = "";
        SessionPwCopy.Visibility = Visibility.Collapsed;
        SessionPwShow.Content = "Reveal";
    }
}
