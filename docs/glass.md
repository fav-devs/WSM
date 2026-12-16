# Visual effects in the macOS VM (Liquid Glass and transparency)

macOS 26 draws its interface with Liquid Glass: translucent bars, sidebars, menus and controls that refract what
is behind them. iOS 26 apps in the iOS Simulator use it too. Earlier WSM builds always turned **Reduce
Transparency** on, in macOS and in every simulated iOS device, so the glass never showed. It is now a choice:

- Manager: **Settings > Mac > Visual effects (Liquid Glass and transparency)**.
- Command line: `wsm glass status|on|off` (`on` = full, `off` = reduced).
- Daemon: `GET/POST /api/settings/macos`, key `transparency`, `full` or `reduced`.
- In the Mac: `wsmg glass status [--json]|on|off`.

The default is **full** (glass on). Reduce Motion is a separate thing and stays as it was: WSM turns it off in
macOS (fluid in-app animations) and on in simulated devices.

## What the user is told (the Manager's dialog)

Pros of full visual effects:

- macOS looks like a real Mac, with Liquid Glass in the macOS interface and in simulator apps.
- Apps developed for iOS 26 look the way they do on a phone.

Cons:

- A little more GPU and CPU work in the VM.
- More of the screen's pixels change, so the picture sent to Windows can use a bit more bandwidth.
- Possible visual glitches with the virtual GPU.

macOS does not need a restart. Apps pick the change up when they are reopened (some only after logging out and in).
A simulated device picks it up when the app is relaunched in the simulator.

## Why it was forced before, and why that changed

Reduce Transparency was turned on to save GPU work when the VM had no usable GPU. With the virtual GPU, Metal 3
works in macOS (an AMD Radeon RX 5700 model, through the Reims virtual GPU), and the glass renders. This was
checked on a real setup: with `reduceTransparency` false in macOS, and `ReduceTransparencyEnabled` and
`EnhancedBackgroundContrastEnabled` false in a simulated device, the simulator's Settings app showed the glass
search bar after it was relaunched.

## What is changed in the Mac

| Where | full | reduced |
|---|---|---|
| macOS: `com.apple.universalaccess` `reduceTransparency` | false | true |
| Every simulated device: `com.apple.Accessibility` `ReduceTransparencyEnabled` | false | true |
| Every simulated device: `com.apple.Accessibility` `EnhancedBackgroundContrastEnabled` | false | true |

- The setting itself is kept in the Mac in `~/Library/Application Support/WSM/transparency` (`full` or `reduced`;
  missing means full), so the trim and the simulator tune follow it even before wsmd has connected.
- Booted simulator devices are changed through `xcrun simctl spawn <udid> defaults write ...`; devices that are
  shut down get the keys written into
  `~/Library/Developer/CoreSimulator/Devices/<udid>/data/Library/Preferences/com.apple.Accessibility.plist`.
  Each device records what was applied in `.wsm-transparency` next to that file.
- `wsm-trim.sh` (every connect), `provision/wsm-offline-setup.sh` (first boot) and `wsm-sim-tune.sh` (when a
  simulator window shows up) write these values from the setting instead of forcing them on. The simulator tune
  still runs its one-time work once per device (`.wsm-tuned`), but applies the transparency keys again whenever
  the device's `.wsm-transparency` differs from the setting.
- macOS protects `com.apple.universalaccess`. Over WSM's exec channel the write normally works; if macOS refuses
  it, `wsmg glass status` shows the real state (`"macos"`), and the Manager's note says so.
- Setup Assistant's grey footer bar, which `reduceTransparency` true causes, still has its workaround in
  `setup_assistant.cpp`; nothing changes there.

## Daemon and command line

Settings: `runtime\config\macos.json`, shared with the SIP setting ([sip.md](sip.md)):
`{"sip":"off","sip_acknowledged":false,"transparency":"full"}`.

- `GET /api/settings/macos` answers the SIP object with a `transparency` object added:
  `{"setting":"full","guest":{...}|null,"pending":false,"problem":"none","note":"..."}`. `guest` is the last
  `wsmg glass status --json` (`setting`, `macos`, `simulators`, `simulators_reduced`), null while macOS is off.
- `POST /api/settings/macos` with `{"transparency":"full"}` or `{"transparency":"reduced"}` stores it, applies it
  now if macOS runs and answers the whole GET object. `{"sip":...}` works as before.
- At every connect wsmd reads the Mac's setting and applies its own if they differ.
- `wsm glass` prints the setting, macOS's state and how many simulated devices are reduced; `wsm glass on|off`
  changes it; `--json` prints the daemon's answer.

## Undo

`wsm glass off` (or the toggle) brings back the earlier behaviour: Reduce Transparency and Increase Contrast on in
every simulated device, Reduce Transparency on in macOS.

## Test steps

1. Update the host (wsmd, wsm, Manager) and the guest payload (`wsm guest update`, or `wsmg install`).
2. `wsm glass` must say `full` and, after the next connect, macOS `full` (`unknown` until the trim has written the
   key once on a fresh Mac). On the Mac:
   `defaults read com.apple.universalaccess reduceTransparency` prints `0`.
3. Open Finder or System Settings (reopen it if it was open): the sidebar and toolbar are translucent glass.
4. iOS Simulator: boot a device, open its Settings app (relaunch it if it was open): the search bar is glass.
   `xcrun simctl spawn booted defaults read com.apple.Accessibility ReduceTransparencyEnabled` prints `0`.
5. `wsm glass off`, reopen Settings in macOS and in the simulator: no glass (solid bars).
   `wsm glass status --json` shows `"macos":"reduced"` and `simulators_reduced` equal to `simulators` (less a
   device that was created but never booted: it has no preferences yet and gets the setting when it first boots).
6. A device that was shut down while you switched: boot it, open Settings: it follows the setting.
7. In the Manager, flip the toggle: the dialog lists the pros and cons; Cancel puts the toggle back and changes
   nothing; confirming changes it and the note under the toggle updates.
8. Stop macOS, change the setting with `wsm glass on`, start macOS: within about 20 s of the connect,
   `wsm glass` shows macOS `full` again.
