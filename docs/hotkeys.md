# Global hotkeys

`RegisterHotKey`-based, owned by `wsmd` (`hotkey_manager.hpp`, pure logic in `hotkeys.hpp`).

| Action | Default | What it does |
|---|---|---|
| Mac Desktop | `Ctrl+Alt+M` | Opens or closes Mac Desktop mode (the existing `desktop-hotkey`; unchanged file). |
| Show or hide all Mac windows | `Ctrl+Alt+H` | Minimizes every visible Mac window; the next press restores the ones it minimized (`RootlessCompositor::toggle_all_minimized`). |
| Quick launcher | `Ctrl+Alt+Space` | A small palette: type to filter the installed Mac apps, Up/Down, Enter opens (same path as the Manager's Open: `POST /api/apps/launch`), Esc closes. |
| Pause or resume macOS | `Ctrl+Alt+P` | Same as the tray's Pause/Resume. |

Settings live in `runtime\config\hotkeys.json` (`{"show-hide":"Ctrl+Alt+H",...}`; empty string = off). The Desktop
chord stays in `runtime\config\desktop-hotkey`. API: `GET /api/settings/hotkeys`, `POST /api/settings/hotkeys`
`{"action":"launcher","chord":"Ctrl+Alt+Space"}` (`""` = off, `"default"` = reset). Manager: Settings > General > Keyboard shortcuts.

Conflicts, two kinds:
- **Between WSM actions** (same chord, any spelling): refused with `409 "<chord> is already used by <action>"`; `GET` lists
  `conflicts` for a file edited by hand.
- **With another program** (what happened to `Ctrl+Alt+M` on the owner's PC): `RegisterHotKey` fails and the row's
  `status` reads `another program already uses <chord>`; the Manager shows it under the row. Pick another chord.

Tested: `wsm_hotkeys_tests` (parse, format, conflicts, settings file, launcher ranking) and `wsm_hotkey_manager_tests`
(real `RegisterHotKey` round trip with a synthesized key press, and the conflict message between two registrations).
Not tested live: the launcher palette on screen and show/hide on real Mac windows (needs streamed windows).
