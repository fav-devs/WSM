#pragma once
// Names between the Mac (POSIX, UTF-8, '/' separated, case-insensitive-but-preserving APFS by default) and Windows
// (UTF-16, '\' separated, case-insensitive). Portable: no Windows API, so it is tested on Linux.
//
// Escape scheme (the same one the old wsmfs Cloud Files provider used, docs/mac-files.md, so names look identical):
//   characters Windows forbids in a name ( < > : " | ? * \ and controls 0x01-0x1F, 0x7F ), a trailing dot or space,
//   and the first character of a reserved device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9, CONIN$, CONOUT$, with or
//   without an extension) are written as U+FF05 followed by two upper-case hex digits; a literal U+FF05 is doubled.
//   So "a:b" shows as "a％3Ab" and "notes." as "notes％2E". Decoding is exact; a malformed escape is refused (the name
//   does not exist on the Mac then, rather than meaning something else).
// Names that are not valid UTF-8 are not shown (they cannot be named from Windows).
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace wsm::macfs {

constexpr char16_t kEscape = 0xFF05;

bool utf8_to_utf16(std::string_view in, std::u16string& out);     // false: invalid UTF-8 (or a NUL)
bool utf16_to_utf8(std::u16string_view in, std::string& out);     // false: unpaired surrogate (or a NUL)

bool is_reserved_device_name(std::u16string_view name);
std::u16string escape_component(std::u16string_view mac_name);    // UTF-16 of the Mac name -> legal Windows name
bool unescape_component(std::u16string_view win_name, std::u16string& out);

// Mac name (UTF-8 bytes) -> Windows name; nullopt if it cannot be shown.
std::optional<std::u16string> mac_to_windows(std::string_view mac_name);
// Windows name -> Mac name (UTF-8); nullopt if malformed or not the canonical escape. Rejects "", ".", "..", "/".
std::optional<std::string> windows_to_mac(std::u16string_view win_name);
// A Windows path relative to the volume root ("\Home\a\b.txt" or "Home\a") -> Mac client path "Home/a/b.txt" ("" = root).
std::optional<std::string> windows_path_to_mac(std::u16string_view win_path);
// And back (each component escaped, joined with '\', with a leading '\').
std::optional<std::u16string> mac_path_to_windows(std::string_view mac_path);

// Mac housekeeping files hidden from Windows by default (.DS_Store, ._*, .Spotlight-V100, .fseventsd, .Trashes, ...).
bool is_mac_metadata(std::string_view mac_name);

// Case-insensitive key for cache lookups. Folds ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic; other letters are
// kept as they are, which only costs a cache miss (the Mac then decides), never a wrong hit.
std::u16string fold_key(std::u16string_view s);
std::string fold_key_utf8(std::string_view mac_path);   // same folding on a UTF-8 path (for the path-keyed caches)

}  // namespace wsm::macfs
