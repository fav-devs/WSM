// Clipboard images and rich text, and files dragged out of Mac apps, between macOS and Windows: guest
// side, the pure part (no AppKit, unit-tested on Linux in tests/guest/test_clip.c). Contracts: docs/clipboard.md, docs/drag-out.md.
//
// Plain text keeps its own path (the window reporter's "C" line and pbcopy). This carries what that
// cannot: images (PNG, plus a packed DIB for Windows apps that only read CF_DIB), HTML and RTF, and the
// plain text of the same copy so the other side sets every format at once.
//
//   guest -> host  "B <base64(json)>"     an offer, queued in the outbox by `wsm_apps watch` when the
//                                         pasteboard changes and holds more than text. The data is in
//                                         ~/Library/Caches/WSM/clip/<id>.<type>; the host copies the
//                                         files it wants (scp) and then puts them on the Windows clipboard.
//   host -> guest  "CLIP <base64(json)>"  the host copied the files to ~/Library/Caches/WSM/clip-in/
//                                         <id>.<type> first. pump stores the document as
//                                         <support>/clip-in.json; `wsm_apps watch` (GUI session) puts
//                                         it on NSPasteboard and deletes the files.
//
// The document, both ways: {"v":1,"id":"<id>","items":[{"type":"png","bytes":1234},...]}
// type: txt (UTF-8), html (UTF-8 document or fragment), rtf, png, dib (BITMAPINFOHEADER + pixels).
// File names never come from the JSON: always <id>.<type> in the fixed folder, id per wsm_id_valid.
#ifndef WSM_CLIP_H
#define WSM_CLIP_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WSM_CLIP_MAX_ITEM   (64u * 1024u * 1024u)   // bytes of one png/dib/rtf/html file
#define WSM_CLIP_MAX_TXT    (4u * 1024u * 1024u)    // bytes of the txt file
#define WSM_CLIP_MAX_JSON   4096u
#define WSM_CLIP_MAX_PIXELS (16u * 1024u * 1024u)   // a bigger image goes as PNG only (no DIB)
#define WSM_CLIPIN_TTL_MS   (30LL * 1000)           // a CLIP document older than this is dropped

typedef enum { WSM_CLIP_TXT, WSM_CLIP_HTML, WSM_CLIP_RTF, WSM_CLIP_PNG, WSM_CLIP_DIB, WSM_CLIP_NTYPES } wsm_clip_type;

const char *wsm_clip_type_name(int type);       // "txt" ... ; NULL when out of range
int wsm_clip_type_from_name(const char *name);  // -1 when unknown
uint64_t wsm_clip_type_max(int type);           // largest file accepted for this type

typedef struct {
    char id[65];
    int n;
    struct { int type; uint64_t bytes; } items[WSM_CLIP_NTYPES];
} wsm_clip_doc;

// The JSON document (malloc'ed), or NULL when d is not valid (see wsm_clip_parse).
char *wsm_clip_json(const wsm_clip_doc *d);
// 0 and d filled for a valid document: "v":1, a valid id, 1..WSM_CLIP_NTYPES items of known, distinct
// types, each 1..wsm_clip_type_max bytes. -1 otherwise.
int wsm_clip_parse(const char *json, size_t len, wsm_clip_doc *d);
// <dir>/<id>.<type>. 0, or -1 when it does not fit or id/type are not valid.
int wsm_clip_path(char *out, size_t outlen, const char *dir, const char *id, int type);
// 1 when <dir>/<id>.<type> exists for every item, as a regular file of exactly the stated size.
int wsm_clip_files_ok(const char *dir, const wsm_clip_doc *d);
// Deletes the clipboard files in dir (names <id>.<type>) whose id is not keep_id (NULL: all of them).
// Other files are left alone. Returns how many were deleted.
int wsm_clip_prune(const char *dir, const char *keep_id);

// ---- guest -> host
// Checks the files (wsm_clip_files_ok), queues "B <base64(json)>" in the outbox and deletes the files
// of every older offer. 0, or -1 (nothing queued).
int wsm_clip_offer(const char *support, const char *dir, const wsm_clip_doc *d, int64_t now_ms);

// ---- host -> guest
// pump: validates the decoded CLIP document and writes it atomically to <support>/clip-in.json
// (a newer one replaces an older one that was not taken yet). 0 or -1.
int wsm_clipin_store(const char *support, const char *json, size_t len);
// wsm_apps watch: 1 when a document younger than WSM_CLIPIN_TTL_MS was waiting and all its files are
// in dir; d is filled and clip-in.json removed (the caller deletes the files once it has read them).
// 0 when nothing was waiting. -1 when one was waiting but was too old, not valid or missing files:
// it is removed, with its files.
int wsm_clipin_take(const char *support, const char *dir, int64_t now_ms, wsm_clip_doc *d);

// ---- images
// A packed DIB (40-byte BITMAPINFOHEADER, 32 bpp BI_RGB, bottom-up, B G R A) from 8-bit RGBA rows
// (top row first, `stride` bytes apart). premultiplied: the colour is divided by alpha first.
// 0 and *out (malloc'ed) / *outlen, or -1 (bad size, more than WSM_CLIP_MAX_PIXELS, no memory).
int wsm_dib_from_rgba(const uint8_t *rgba, uint32_t width, uint32_t height, size_t stride, int premultiplied,
                      uint8_t **out, size_t *outlen);
// Offset of the pixel bits in a packed DIB (after the header, the bit masks of a 40-byte BI_BITFIELDS
// header and the colour table), or 0 when it is not a DIB this code accepts: header of 40, 108 or 124
// bytes, 1 plane, 1/4/8/16/24/32 bpp, BI_RGB or BI_BITFIELDS, non-zero size, pixels all present.
size_t wsm_dib_bits_offset(const uint8_t *dib, size_t len);
// A .bmp file (14-byte BITMAPFILEHEADER + the DIB) that NSBitmapImageRep reads. 0 or -1 (not a DIB).
int wsm_bmp_from_dib(const uint8_t *dib, size_t len, uint8_t **out, size_t *outlen);

// ---- drag Mac -> Windows (docs/drag-out.md)
// `wsm_apps watch` sees a drag start (the drag pasteboard changes while the left button is down) and
// queues "D <base64(json)>": {"v":1,"id":"<id>","files":[{"path":"/abs/path","bytes":N,"dir":false}]}.
// The host starts a Windows drag with these files when the pointer leaves the Mac window.
#define WSM_DRAG_MAX_FILES 64
#define WSM_DRAG_MAX_PATH  1024
typedef struct { const char *path; uint64_t bytes; int dir; } wsm_drag_file;
// The D document (malloc'ed). Files whose path is not absolute, longer than WSM_DRAG_MAX_PATH or holds a
// control character are left out, and so is everything past WSM_DRAG_MAX_FILES. NULL when no file is
// left or id is not valid.
char *wsm_drag_json(const char *id, const wsm_drag_file *files, size_t n);
// Queues "D <base64(json)>" (30 s, newest only). 0, or -1 (nothing valid, or the outbox failed).
int wsm_drag_offer(const char *support, const char *id, const wsm_drag_file *files, size_t n, int64_t now_ms);

// ---- download progress on the taskbar (docs/taskbar-progress.md)
// `wsm_apps watch` follows the file progress macOS publishes in ~/Downloads (NSProgress) and queues
// "P <base64(json)>": {"v":1,"active":N,"permille":P,"bundle":"<app>"}. permille is 0..1000, or -1 when
// no active download knows its size; active 0 means idle (the host clears the bar).
typedef struct { int64_t done, total; } wsm_progress_item;   // one download; total <= 0: size unknown
// Sums the items: *active = n, *permille = done/total over the items with a known size (0..1000), or -1
// when none has one. Items with done > total count as done == total.
void wsm_progress_sum(const wsm_progress_item *items, size_t n, int *active, int *permille);
// The P document (malloc'ed), or NULL. bundle is left out when NULL, empty or not a valid bundle id.
char *wsm_progress_json(int active, int permille, const char *bundle);
// When to send: at once when the state changes (idle <-> active, size known <-> unknown, other app);
// while active, a change of at least 1 % at most once a second, any other change after 5 s, and the
// same value again every WSM_PROGRESS_REFRESH_MS (the host drops a bar it has not heard about for 30 s).
#define WSM_PROGRESS_REFRESH_MS 10000
typedef struct { int sent; int active; int permille; int64_t last_ms; char bundle[256]; } wsm_progress_emitter;
// 1 when this state is to be sent now (and records it as sent), else 0. Idle is never sent first.
int wsm_progress_due(wsm_progress_emitter *e, int active, int permille, const char *bundle, int64_t now_ms);
// Queues "P <base64(json)>" (10 s, newest only). 0, or -1.
int wsm_progress_offer(const char *support, int active, int permille, const char *bundle, int64_t now_ms);

#ifdef __cplusplus
}
#endif
#endif
