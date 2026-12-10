# Dragging files out of Mac apps onto Windows

Drag a file from Finder, Mail, Photos or any Mac app that drags files. Once the pointer leaves the Mac
window, the drag becomes a normal Windows drag: drop it on the desktop, into an Explorer folder, or into
an email. The other way, Windows → Mac, already worked: files dropped on a Mac window open there, or drop
at the pointer.

**UNTESTED ON A MAC OR ON WINDOWS.** Written without either. The pure parts are unit-tested on Linux:
`tests/guest/test_clip.c` (the `D` offer) and `tests/wsm_drag_tests.cpp` (gate, plan, names, and the
staging command run for real under `/bin/sh`). The AppKit timer (`wsm_apps.m`), the compositor's
`DoDragDrop` and `DragOut` (`drag_out.cpp`) are not.

## What happens

1. **Mac: a drag starts.** `wsm_apps watch` reads the drag pasteboard's `changeCount` every 0.1 s. When it
   changes while the left button is down, a drag is being made. If it holds file URLs, `wsm_apps` queues
   `D <base64(json)>`. The paths are in NFC: Windows does not normalise names, and APFS lookups ignore the
   form. The line reaches the host through `pump`, usually within about a second.
2. **Windows: the pointer leaves.** The compositor holds the mouse capture while a button is down. On
   every move outside the window, and outside every other Mac window (`WindowFromPoint`), it calls the
   `drag_out` callback. `DragOut::on_leave` asks `macdrag::Gate`: is the button still down, did the
   offer arrive during this press, is it under 30 s old, and is this the first time for this press? If
   not, the move goes to the Mac as before. A slow offer is picked up on a later move.
3. **The Mac lets go.** WSM sends Esc, which cancels the drag in macOS (the icon slides back), and then
   the button up.
4. **Windows takes over.** The compositor releases the capture and runs `DoDragDrop`. The data object
   holds `CF_HDROP`, `Preferred DropEffect` = copy, and a private `WSM.MacDrag` marker. The marker stops
   WSM's own drop target from dropping the files back into the Mac if the pointer returns over a Mac
   window.
5. **Files.** `macdrag::plan` sorts them:
   - **On a shared Windows drive** (`~/Windows/<letter>/...`, the drive shared and sharing on): dropped
     as their Windows path (`C:\Users\...`). Nothing is copied. A whole drive is never dropped.
   - **Anything else:** staged in the guest under `~/Library/Caches/WSM/drag/<id>/<n>`, by a hard link
     (instant, same volume) or else a copy. Then scp copies them to `<WSM>\runtime\drag\<id>\<name>`,
     each to `<name>.part` first and then renamed, so a partial file never has the final name. The copy
     starts as soon as the drag leaves the window.
   - **Left out:** Mac folders (scp copies single files only) and anything past 1 GiB in total. If
     nothing is left, the drag stays in macOS.
6. **Drop.** When the button is released, `IDropSource::QueryContinueDrag` waits, with the wait cursor,
   until the copies are done: up to 10 minutes. Only then does the drop target see the drop. A failed
   copy cancels the drop.
7. **Cleanup.** The guest staging folder goes as soon as the copy ends, and older ones (an hour) at the
   next drag. On Windows, drag folders older than an hour go at the next drag. Explorer may still be
   copying out of a recent one.

Windows names come from `macdrag::windows_safe_name`:
- `<>:"/\|?*` and control characters become `_`;
- trailing dots and spaces go;
- device names (`CON`, `COM1` ...) get a `_` in front;
- the name is cut to 200 characters, keeping the extension;
- a clash within one drag becomes `name (2).ext`.

## The `D` line

```json
{"v":1,"id":"d1733780000000-412","files":[{"path":"/Users/wsm/Desktop/a b.txt","bytes":12,"dir":false}]}
```

- `id`: 1..64 of `[A-Za-z0-9._-]`.
- `files`: up to 64 entries. Each `path` is absolute, at most 1024 bytes, with no control characters and
  no `.`/`..` components. Invalid entries are dropped.
- Lives 30 s in the outbox, and only the newest waits.
- Staged paths are always `<id>/<n>`. The guest path is only used single-quoted in the staging command.

## Files

| Side | File | What |
|------|------|------|
| guest | `src/wsm-guest-agent/common/wsm_clip.{h,c}` | `wsm_drag_json`, `wsm_drag_offer` |
| guest | `src/wsm-guest-agent/wsm_apps.m` | `dragStep` (0.1 s timer) |
| guest | `src/wsm-guest-agent/common/wsm_outbox.c` | `D` kind: 30 s, newest only |
| host | `src/wsm-runtime/include/wsm/drag_model.hpp` | offer, gate, plan, names, staging commands |
| host | `src/wsm-runtime/src/drag_out.{hpp,cpp}` | button tracking, Mac cancel, copy worker |
| host | `src/wsm-compositor/src/compositor.cpp` | `drag_out` callback, `OutDataObject`, `OutDropSource`, marker check in the drop target |

## Not verified (needs a Mac and Windows)

- That the drag pasteboard's `changeCount` moves, as read from `wsm_apps watch`, when Finder or another
  app starts a drag.
- That Esc cancels every app's drag. Some apps may finish the drag on the button up instead. They would
  drop at the window edge.
- Explorer's behaviour while `QueryContinueDrag` waits for a big copy.
- Dragging between two Mac windows shown as separate Windows windows: those moves stay with the Mac,
  because the pointer is over a WSM window.
