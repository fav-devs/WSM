// Reversible mapping between macOS (POSIX, UTF-8, usually NFD or NFC) names and Windows names.
//
// Policy (also in docs/mac-files.md):
//  * Remote names are shown as NFC UTF-16. Names sent back to the Mac are the NFC form Windows
//    gives us; APFS is normalization-insensitive so lookups still match NFD originals.
//  * Characters Windows forbids ( < > : " | ? * \ ), control characters, a literal U+FF05 (the
//    escape character, written doubled), a trailing dot or space, and the first letter of a reserved device name
//    (CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or without extension) are written as U+FF05 plus
//    two hex digits ("a:b" -> "a%3Ab" using the fullwidth percent sign). Decoding is exact.
//  * Names that are not valid UTF-8, or whose Windows path would be too long, are skipped (never
//    shown) and counted/logged. Names that collide case-insensitively keep the first, skip the rest.
//  * Mac metadata (.DS_Store, ._*, .Spotlight-V100, .fseventsd, .Trashes, ...) is hidden.
#pragma once
#include <string>
#include <vector>

namespace wsmfs {

constexpr wchar_t kEscape = 0xFF05;

bool utf8_to_utf16(const std::string& in, std::wstring& out);   // false if invalid UTF-8
std::string utf16_to_utf8(const std::wstring& in);
std::wstring to_nfc(const std::wstring& in);
std::wstring fold_key(const std::wstring& nfc_name);             // case-insensitive comparison key

bool is_mac_metadata_name(const std::string& remote_name);
bool is_reserved_device_name(const std::wstring& name);

// Escape a single remote name (already NFC UTF-16) into a Windows-legal component.
std::wstring escape_component(const std::wstring& name);
// Inverse of escape_component. Returns false on a malformed escape.
bool unescape_component(const std::wstring& name, std::wstring& out);

enum class SkipReason { None, Hidden, InvalidUtf8, PathTooLong, CaseCollision, EmptyName };
const char* skip_reason_name(SkipReason r);

struct MappedName {
    std::string remote;     // exact bytes from the guest
    std::wstring local;     // Windows component name
    SkipReason skip = SkipReason::None;
};

// Map one directory's entries. `local_dir_len` is the length of the Windows directory path
// (including the sync root) so the resulting full path can be limited to `max_path`.
std::vector<MappedName> map_directory(const std::vector<std::string>& remote_names, size_t local_dir_len,
                                      size_t max_path = 240);

// Remote name a Windows component refers to (unescape + UTF-8). Empty on malformed input.
std::string local_to_remote_name(const std::wstring& local);

}  // namespace wsmfs
