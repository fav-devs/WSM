# WSM Manager UI design

The Manager is a Windows 11 utility, so it is built like one: a left navigation pane,
flat cards on a plain surface, the system font, the system accent behaviour, and nothing
that moves unless it explains a change. It is vanilla HTML, CSS and JS with no
dependencies and no network assets. Screenshots are in `docs/media/ui-redesign/`.

## Structure

- **Library** (`index.html`): a navigation pane (Apps, Settings) with a runtime panel at
  its foot, and an app shelf. The runtime panel answers "is macOS on and what is it
  using": state, memory in use against its allocation, uptime, open apps, CPU cores,
  and Sleep or Shut down. A running app shows a short bar under its icon (the taskbar
  pattern) and the word "Open", so state is never colour alone.
- **Settings** is a page in the same shell, not a drawer. Each setting is a card row:
  title and plain description on the left, one control on the right. Switches use
  `role="switch"`.
- **Setup wizard** (`setup.html`): a step rail, one centred column (640 px), and a
  command bar fixed at the bottom with the primary action on the right.
- Dialogs are native `<dialog>` elements, including the confirmations that used to be
  `confirm()` calls.

## Type

System fonts only: Segoe UI Variable (Text, Display), then Segoe UI, then `system-ui`.
Mono (Cascadia Mono, Consolas) is used for paths and the password field.

| Role | Size | Weight |
|---|---|---|
| Display (page title) | 28 | 600 |
| Title (install stage) | 24 | 600 |
| Subtitle (dialogs, empty state) | 18 | 600 |
| Lede | 15 | 400 |
| Body | 14 | 400 / 600 |
| Caption | 12 | 400 |

Numbers that change (memory, uptime, percent) use tabular figures.

## Colour tokens

Both schemes are defined in `styles.css` and follow `prefers-color-scheme`. Every text
and background pair is at least 4.5:1 (checked by `tools/ui-mock/shots.mjs`, see the
test report).

| Token | Light | Dark |
|---|---|---|
| `--bg` | #f3f3f3 | #15171e |
| `--side` | #ececef | #101218 |
| `--card` | #ffffff | #1e212a |
| `--line` | #e0e0e5 | #2b2f3a |
| `--ink` / `--ink-2` / `--ink-3` | #17181c / #4a4d55 / #5f626c | #f2f3f6 / #b9bdc9 / #99a0af |
| `--accent` / `--on-accent` | #0060c0 / #fff | #60cdff / #00253b |
| `--ok` `--warn` `--bad` | #0e6b35 #7a5200 #b3261e | #6ccb8f #f0c24f #ff9a92 |

Status tones also change shape: running is a filled circle, resting is a ring, a fault is
a diamond. In `forced-colors: active` every surface, border, focus ring and selected state
maps to system colours.

The page paints opaque surfaces instead of relying on Mica. The host window currently
forces a dark title bar and Mica regardless of the Windows theme, so an opaque page is
the only way both schemes read correctly. See the test report for the follow-up.

## Spacing and shape

A 4 px base: 4, 8, 12, 16, 24, 32, 48. Controls have a 4 px radius, cards and dialogs 8 px,
which are the Windows 11 values. Borders are 1 px; there are no gradients, glows or
blurred panes. The only shadow is on floating layers (menu, dialog, toast).

## Components

Buttons (default, primary, subtle, small), icon button, switch, select, chip radio
(wizard resources), status dot, notice (warn, bad, ok), settings card row, tile, stage
list, progress bar, dialog, menu, toast. Icons are one stroke set in `icons.svg`
(16 px, 1.4 px stroke, `currentColor`).

## Motion

120 ms for hover and press, 200 ms for entering panes and toasts. Easing is
`cubic-bezier(.2, 0, 0, 1)`. Nothing loops except two signals that mean "work is
happening": the stage spinner and the indeterminate bar (downloading and copying have
no honest overall percent). Under `prefers-reduced-motion` all animation is cut to
near zero and the indeterminate bar becomes a static dimmed bar.

## Copy

Short, specific, no marketing words, no emoji. Errors say what happened and what to do
next. Estimates say "about" and are the daemon's own `minutes`; elapsed time is measured
by the page, and no remaining-time figure is invented.

## UI v2 (feature/ui-v2)

The look is unchanged: flat surfaces, 4 and 8 px radii, system fonts, no blur or gradients. An attempt at a macOS
"Liquid Glass" Manager was dropped on feedback; the glass that matters is macOS's own, inside Mac apps, which the
Manager doesn't render.

- **Structure:** the sidebar now holds a Search field (Ctrl+K), Apps, a Mac group (Desktop, Files, Developer,
  Snapshots), a Runtime group (Performance, Settings) and the runtime panel. Group labels are sentence case. Pages
  deep-link with `#desktop`, `#files`, `#developer`, `#snapshots`, `#performance`, `#settings`.
- **Copy rule:** a page title, groups, and rows with a title and at most one short line. No subtitles under titles
  except the Apps status line.
- **New components:** segmented control (scaling, window style), card (Performance), sparkline, "Soon" tag (disabled
  controls for features without daemon support), palette dialog.
- **Logo:** `assets/brand/wsm-logo.svg`, two stacked glass-like window panes on a rounded square. `wsm-tray.svg` is the
  simplified drawing used for 16 to 40 px and in `wsm.ico`; the SVG master is used from 48 px up.
- Feature status and daemon contracts: `docs/feature-roadmap-ui.md`.

## Mac desktop mode

Mac desktop is a second way to see macOS: the whole desktop in one Windows window or full
screen, instead of one window per app. It is an entry point in the library, not a mode
buried in settings.

- **Library header:** "Open Mac desktop" (secondary) sits beside "Install app" (primary).
  While the desktop is open the button reads "Back to app windows", a notice under the
  header says which monitor it is on and which shortcut switches back, and the runtime
  panel shows `Mode: Mac desktop` or `App windows`. If `/api/desktop` is missing (404) the
  button is disabled with a tooltip and the settings section says the feature isn't
  available in this version.
- **Desktop page:** a status card (open or closed, Mac screen size, window size, whether keys go to the Mac), then
  Display (monitor, scaling with a one-line note, window style, hide the Windows cursor, match resolution) and
  Keyboard (Ctrl as Command, send system keys, the rebindable toggle hotkey with Turn off, the fixed release
  shortcut). While the desktop is closed the choices are stored and applied on the next Open; while it is open each
  change is sent at once. A missing endpoint (404) disables everything with one line of text.
- **Contract:** the real `GET/POST /api/desktop` and `POST /api/settings/desktop-hotkey` (see
  `docs/feature-roadmap-ui.md` for how it differs from the first draft).

### Overlay spec (native, not built here)

A 40 px bar centred on the top edge, hidden until the pointer rests within 4 px of the edge
for 250 ms; it slides in over 120 ms and hides 1.5 s after the pointer leaves (instantly
under reduced motion; it also opens with the release hotkey). Left to right: Exit desktop
(returns to app windows), a scale-mode menu (Fit, Fill, Integer, 1:1, current one
marked), Release input (changes to "Capture input" while released), and the guest
resolution as text. Surface is `--card` with a 1 px `--line` border and 8 px bottom
radius; focus rings as in the app. While input is captured the overlay never takes keys
except Esc, which closes it. High contrast uses system colours.

### Tray menu spec

Icon states: filled (running), ring (resting or shut down), diamond badge (needs
attention). Menu, top to bottom: status line (disabled item, e.g. "macOS running, 3.1 GB");
Pause or Resume; Open Mac desktop (checked when open; "Back to app windows" then);
separator; open apps, one item each, click focuses its window; Open WSM; Settings;
separator; Quit WSM (asks first when apps are open). Items that don't apply are disabled,
never hidden, so the menu keeps its shape.

## Accessibility

Visible 2 px focus ring in the text colour on every control; headings take focus on
screen change; the wizard resource choices are radio groups with arrow-key support;
progress uses `role="progressbar"` with a text value; the context menu supports arrow
keys, Escape and returns focus; status text is in live regions. Layout holds from 900x600
(sidebar 220 px) and collapses to an icon rail below 760 px. Sizes are in px, so Windows
DPI scaling from 100 to 200 percent scales them with the page zoom.
