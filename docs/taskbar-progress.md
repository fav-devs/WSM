# Mac download progress on the Windows taskbar

While Safari (or another Mac app) downloads into `~/Downloads`, the taskbar button of that app's
window on Windows fills up green, the same bar Edge or Explorer shows for their own downloads and copies.
A download whose size is not known shows the moving (indeterminate) bar. Finder copies into
`~/Downloads` or `~/Desktop` show the same way on Finder's windows.

**UNTESTED ON A MAC OR ON WINDOWS.** Written without either. The pure parts are unit-tested on Linux:
`tests/guest/test_clip.c` (sum, `P` document, when to send) and `tests/wsm_progress_tests.cpp` (parsing,
which buttons get which bar, staleness, disconnects, the `Integration` wiring). The AppKit part
(`wsm_apps.m`) only passes the Linux syntax check (`tests/guest/check_objc.sh`), and the compositor's
`ITaskbarList3` calls only pass the MinGW syntax check.

## What happens

1. **Mac: macOS publishes file progress.** Apps that download or copy files publish an `NSProgress` for
   the file (this is what draws the progress pie on a file in Finder). `wsm_apps watch` subscribes with
   `+[NSProgress addSubscriberForFileURL:withPublishingHandler:]` to `~/Downloads` and `~/Desktop`. Each
   progress that appears is kept until it is unpublished, together with the app that was frontmost when
   it appeared: the app that started the download. At most 256 are kept, and 64 are summed.
2. **Mac: the sum.** Every 0.5 s (the `step:` timer) the unfinished ones are summed: done bytes over total
   bytes for those that know their size (`wsm_progress_sum`), as permille (0..1000), or -1 when none
   knows its size. The bar goes on the app of the oldest download.
3. **Mac: when to send** (`wsm_progress_due`): at once when downloads start or stop, when the size
   becomes known or unknown, and when the app changes. While active: a change of at least 1 % at most
   once a second, a smaller change after 5 s, and the same state again every 10 s. Idle is sent once. Nothing
   is sent while the host is away.
4. **The line.** `P <base64(json)>`, `{"v":1,"active":N,"permille":P,"bundle":"com.apple.Safari"}`.
   It lives 10 s in the outbox and only the newest waits. The reporter passes it on like the other
   lines.
5. **Windows.** `guestint::Integration` hands it to `macprogress::Tracker`. Every second the wsmd loop
   asks for the changes on the Mac windows shown on Windows: the windows of that bundle get the bar,
   every other window gets none, and only differences go to the compositor. The compositor calls
   `ITaskbarList3::SetProgressValue` / `SetProgressState` on the pump thread (`WM_WSM_PROGRESS`), and
   applies the bar again when Explorer recreates the button (`TaskbarButtonCreated`).

## Clearing

A bar never outlives its downloads by long:

- the idle line (`active` 0) clears it at once;
- no `P` line for 30 s (the guest refreshes every 10 s while active) clears it: a stopped agent, a lost
  idle line, or a host that was away;
- a guest disconnect clears it;
- a window that closes takes its bar with it.

## Limits

- **Which app.** macOS does not say which app publishes a progress. The frontmost app at the moment the
  download appears is a good guess for a browser download (you just clicked the link), and wrong for a
  download that starts in the background. With no window of that app on Windows, no bar shows.
- **Folders.** Only progress for files directly in `~/Downloads` and `~/Desktop` is followed; downloads
  and copies into other folders show no bar.
- **One bar.** Downloads from several apps are summed into one bar on the oldest download's app.
- **Apps.** Only apps that publish `NSProgress` for the file show a bar. Safari and Finder do (that is
  the pie on the file in Finder); an app that only writes a partial file shows nothing.

## Code

| Part | Where |
| --- | --- |
| Sum, `P` document, when to send, queueing | `src/wsm-guest-agent/common/wsm_clip.c` (`wsm_progress_*`) |
| Subscription, the 0.5 s step | `src/wsm-guest-agent/wsm_apps.m` (`progressWatch`, `progressStep`) |
| `P` in the outbox (10 s, newest only) | `src/wsm-guest-agent/common/wsm_outbox.c` |
| Parsing, `Tracker` | `src/wsm-runtime/include/wsm/progress_model.hpp` |
| Wiring | `guest_integration.hpp` (`progress_changes`), `wsmd.cpp` (1 s loop) |
| Taskbar | `compositor.cpp` (`set_window_progress`, `apply_progress`) |
