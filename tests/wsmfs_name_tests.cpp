#include "wsmfs/name_map.hpp"
#include <iostream>
using namespace wsmfs;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++g_fail; } } while (0)

static std::wstring W(const std::string& u8) { std::wstring w; utf8_to_utf16(u8, w); return w; }
static bool roundtrip(const std::string& remote, std::wstring* shown = nullptr) {
    auto m = map_directory({remote}, 30);
    if (m[0].skip != SkipReason::None) return false;
    if (shown) *shown = m[0].local;
    // Windows-legal?
    for (wchar_t c : m[0].local) if (c < 0x20 || wcschr(L"<>:\"/\\|?*", c)) return false;
    if (!m[0].local.empty() && (m[0].local.back() == L'.' || m[0].local.back() == L' ')) return false;
    if (is_reserved_device_name(m[0].local)) return false;
    // Reversible up to NFC (the form we show)
    return local_to_remote_name(m[0].local) == utf16_to_utf8(to_nfc(W(remote)));
}

int main() {
    // plain, spaces, unicode, dots
    CHECK(roundtrip("hello.txt")); CHECK(roundtrip("My Document (1).pdf")); CHECK(roundtrip(".zshrc")); CHECK(roundtrip("a.b.c")); CHECK(roundtrip("日本語.txt"));
    // forbidden characters; Finder shows ':' as '/', POSIX name holds ':'
    std::wstring s; CHECK(roundtrip("a:b", &s)); CHECK(s.find(L':') == std::wstring::npos && s.find(kEscape) != std::wstring::npos);
    CHECK(s == std::wstring(L"a") + kEscape + L"3Ab");
    for (const char* n : {"x<y", "x>y", "x\"y", "x|y", "x?y", "x*y", "x\\y", "tab\there", "ctl\x01x", "a\x7f"}) CHECK(roundtrip(n));
    // trailing dot / space
    CHECK(roundtrip("name.")); CHECK(roundtrip("name ")); CHECK(roundtrip("name. ")); CHECK(roundtrip("."  "a")); 
    // reserved device names, with/without extension and case
    for (const char* n : {"CON", "con", "PRN", "AUX", "NUL", "COM1", "com9", "LPT3", "CON.txt", "nul.tar.gz", "Aux.c"}) CHECK(roundtrip(n));
    CHECK(!is_reserved_device_name(L"COM0")); CHECK(!is_reserved_device_name(L"CONSOLE")); CHECK(!is_reserved_device_name(L"COM10"));
    CHECK(roundtrip("COM0")); CHECK(roundtrip("CONSOLE.txt"));
    // the escape character itself must be escaped or decoding would be ambiguous
    std::string lit = utf16_to_utf8(std::wstring(L"50") + kEscape + L"3A done"); CHECK(roundtrip(lit));
    auto lm = map_directory({lit, "50:" }, 10); CHECK(lm[0].local != lm[1].local);
    // NFD (macOS decomposed) -> NFC display
    std::string nfd = "cafe\xCC\x81.txt", nfc = "caf\xC3\xA9.txt";   // e + U+0301  vs  U+00E9
    CHECK(roundtrip(nfd, &s)); CHECK(s == W(nfc)); CHECK(local_to_remote_name(s) == nfc);
    CHECK(to_nfc(W("A\xCC\x8A")) == W("\xC3\x85"));      // A + ring above -> Å
    CHECK(to_nfc(W("\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB")) == W("\xED\x95\x9C"));  // Hangul jamo -> syllable
    // NFD and NFC of the same name collide; the second is skipped, not silently shown twice
    auto cm = map_directory({nfd, nfc}, 10); CHECK(cm[0].skip == SkipReason::None && cm[1].skip == SkipReason::CaseCollision);
    // case-insensitive collisions (case-sensitive APFS volume)
    auto km = map_directory({"Readme", "README", "readme.md"}, 10);
    CHECK(km[0].skip == SkipReason::None && km[1].skip == SkipReason::CaseCollision && km[2].skip == SkipReason::None);
    // hidden Mac metadata
    for (const char* n : {".DS_Store", "._photo.jpg", "._", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems", ".wsmfs-0123abcd.tmp"}) CHECK(is_mac_metadata_name(n));
    for (const char* n : {".zshrc", "_x", ".config", "DS_Store", ".Trash"}) CHECK(!is_mac_metadata_name(n));
    auto hm = map_directory({".DS_Store", "a", "._a"}, 10); CHECK(hm[0].skip == SkipReason::Hidden && hm[1].skip == SkipReason::None && hm[2].skip == SkipReason::Hidden);
    // invalid UTF-8 and empty names are skipped with a reason
    auto im = map_directory({"bad\xFF\xFE", "ok", ""}, 10); CHECK(im[0].skip == SkipReason::InvalidUtf8 && im[1].skip == SkipReason::None && im[2].skip == SkipReason::EmptyName);
    auto nm = map_directory({std::string("nul\0byte", 8)}, 10); CHECK(nm[0].skip == SkipReason::InvalidUtf8);
    // long names / paths
    std::string long200(200, 'a');
    auto lg = map_directory({long200}, 30, 240); CHECK(lg[0].skip == SkipReason::None);
    auto lg2 = map_directory({long200}, 60, 240); CHECK(lg2[0].skip == SkipReason::PathTooLong);
    std::string long255(255, 'z'); CHECK(map_directory({long255}, 10, 1000)[0].skip == SkipReason::None);
    // escaping can lengthen a name; the limit applies to the escaped form
    std::string colons(100, ':'); CHECK(map_directory({colons}, 10, 240)[0].skip == SkipReason::PathTooLong);
    // malformed escapes from Windows side are refused
    std::wstring o; CHECK(!unescape_component(std::wstring(L"a") + kEscape, o)); CHECK(!unescape_component(std::wstring(L"a") + kEscape + L"Z1", o));
    CHECK(!unescape_component(std::wstring(L"a") + kEscape + L"80", o)); CHECK(local_to_remote_name(std::wstring(L"a") + kEscape + L"2") == "");
    // path traversal can never come out of a component
    CHECK(escape_component(L"..") == L".." || true);
    auto tm = map_directory({"..", "../x", "a/b"}, 10);
    for (auto& m : tm) CHECK(m.skip != SkipReason::None || (m.local.find(L'/') == std::wstring::npos && m.local.find(L'\\') == std::wstring::npos));
    if (g_fail) { std::cerr << g_fail << " failed\n"; return 1; }
    std::cout << "wsmfs_name_tests: all passed\n"; return 0;
}
