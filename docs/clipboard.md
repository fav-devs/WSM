# Shared clipboard: images and rich text

Copy a picture, a web page selection or formatted text in a Mac app and paste it in a Windows app, and the
other way round. Plain text crossed before this and still goes the same way. This adds what text can't
carry: images, HTML and RTF.

**UNTESTED ON A MAC OR ON WINDOWS.** Written without either. The pure parts are unit-tested on Linux:
`tests/guest/test_clip.c` (guest) and `tests/wsm_clip_tests.cpp` (host). The AppKit part
(`wsm_apps.m`) and the Win32 part (`services.cpp`, `clip_transfer.cpp`) are not.

## What crosses

| Format | Mac pasteboard | Windows clipboard | File type |
|--------|----------------|-------------------|-----------|
| Plain text of the same copy | `public.utf8-plain-text` | `CF_UNICODETEXT` | `txt` |
| HTML | `public.html` | `HTML Format` (CF_HTML) | `html` |
| RTF | `public.rtf` | `Rich Text Format` | `rtf` |
| Image | `public.png` (+ `public.tiff` when set from Windows) | `PNG` | `png` |
| Image, bitmap | (made from the image) | `CF_DIB` | `dib` |

Rules:

- **Plain text only:** nothing new happens. The text path (below) carries it, as before.
- **Mac → Windows image:** both `png` and `dib` are sent. `dib` is drawn by the guest into a known layout
  (32-bit, bottom-up, straight alpha) so Windows apps that only read bitmaps, such as Paint, can paste it.
  An image over 16 megapixels goes as PNG only.
- **RTF without HTML on the Mac** (TextEdit): the guest also makes HTML from it, because Windows apps paste
  HTML more often than RTF.
- **Finder file copies** put the file's icon on the pasteboard next to its URL. That icon is not sent;
  copying files is not covered yet.
- **Windows → Mac image:** `PNG` when the clipboard has it, else `CF_DIB`. Windows always offers `CF_DIB`
  for any bitmap. When the copy also has text, HTML or RTF, only a real `PNG` rides along. Word and Excel put
  a bitmap of every text selection on the clipboard, and rendering it is slow.
- **Limits:** 64 MiB per file, 4 MiB of text. Bigger formats are left out; the rest still go.

## How it moves

Files go with scp, the same way app installs and icons do. The protocol lines only describe them.

**Mac → Windows**

1. `wsm_apps watch` (LaunchAgent, Aqua session) checks `NSPasteboard.changeCount` every 0.5 s. The
   window reporter can't do this: its changeCount never moves, issue #163. When the pasteboard changes,
   not by WSM, and holds more than text, it writes the formats to
   `~/Library/Caches/WSM/clip/<id>.<type>` and queues `B <base64(json)>` in the outbox. Older offers'
   files are deleted. A `B` line lives 30 s, and a newer one replaces an older one that is still waiting.
   Nothing is offered while no host is listening.
2. The reporter's pump passes `B` lines on (`^[NUAMLB] ...`).
3. `ClipTransfer` (wsmd) copies each file, checks its size, and builds the Windows formats
   (`clip::windows_formats`; HTML is wrapped into CF_HTML). It puts them all on the clipboard in one
   `OpenClipboard` with `ClipboardBridge::set_host_rich`.

**Windows → Mac**

1. `ClipboardBridge` reads `HTML Format`, `Rich Text Format` and `PNG` with the text on every change.
   `CF_DIB` is read only when nothing else is there. The rich callback runs when any of these exist.
2. `clip::plan_to_mac` picks the files. The same content isn't sent twice in a row (`RepeatGuard`):
   Office raises several clipboard updates for one copy.
3. `ClipTransfer` clears `~/Library/Caches/WSM/clip-in/`, copies the files there and sends
   `CLIP <base64(json)>` through `host-commands`.
4. `pump` validates the document and stores it as `<support>/clip-in.json`; a newer one replaces it.
   `wsm_apps watch` takes it within 0.5 s if it is under 30 s old and every file is there with its stated
   size. It puts every format on the pasteboard as one `NSPasteboardItem` (an image also as TIFF) and
   deletes the files.

The text path is unchanged and runs alongside: `C <b64>` lines and `pbcopy`. With a rich copy the text
arrives first, then the full set replaces it. A guest without the new `wsm_apps` still gets the text.

### The document (`B` and `CLIP`)

```json
{"v":1,"id":"m1733780000000-3","items":[{"type":"txt","bytes":5},{"type":"html","bytes":120}]}
```

- `id`: 1..64 of `[A-Za-z0-9._-]`, not `.`/`..`. The guest starts it with `m`, the host with `w`.
- `items`: 1..5 distinct types (`txt`, `html`, `rtf`, `png`, `dib`), each 1 byte..64 MiB (`txt` 4 MiB).
- File names are always `<id>.<type>` in the fixed folder. Nothing in the JSON is used as a path, and
  unknown members are ignored.
- At most 4096 bytes of JSON.

### No echo, no stale copies

- **Windows side.** `ClipboardBridge` records the clipboard sequence number right after each of its own
  writes and ignores the change notification for it. A notification that arrives during a write is
  checked again 30 ms later. It never waits on the writer: `EmptyClipboard` sends `WM_DESTROYCLIPBOARD`
  to the bridge's thread, so waiting there would deadlock both.
- **Guest side.** `wsm_apps watch` remembers the `changeCount` of its own write and doesn't offer it back.
- **Text.** The text of a rich copy is recorded in `WindowStreamer::note_clipboard_text`, so the same text
  coming back on the `C` line is dropped.
- **Newest copy wins.** `ClipTransfer` keeps one slot per direction. When both wait, only the newer runs.
  A transfer stops as soon as anything newer is copied on either side. A Mac offer is not applied if the
  Windows clipboard changed after it arrived, unless WSM's own text path made the change.

## Files

| Side | File | What |
|------|------|------|
| guest | `src/wsm-guest-agent/common/wsm_clip.{h,c}` | document, file checks, offer/take, DIB writer, BMP header |
| guest | `src/wsm-guest-agent/wsm_apps.m` | pasteboard watch and write (`clipStep`) |
| guest | `src/wsm-guest-agent/wsm_bridge.c` | `CLIP` command → `wsm_clipin_store` |
| guest | `src/wsm-guest-agent/common/wsm_outbox.c` | `B` kind, 30 s TTL, newest only |
| host | `src/wsm-runtime/include/wsm/clip_model.hpp` | document, CF_HTML, DIB check, format rules, repeat guard |
| host | `src/wsm-runtime/src/clip_transfer.{hpp,cpp}` | the scp worker |
| host | `src/wsm-services/src/services.cpp` | `ClipboardBridge`: rich read/write, sequence-number echo guard |

## Not verified (needs a Mac and Windows)

- That `wsm_apps watch`'s `changeCount` moves for copies made in other apps. It is an AppKit app with a run
  loop, unlike the reporter.
- The image layout from `CGBitmapContext`: premultiplied RGBA, top row first.
- What Paint, Word, Chrome and Outlook paste from the formats set here, and what Pages, Notes, Mail and
  Preview paste from the formats set on the Mac.
- How long a 30 MB bitmap takes over scp.
