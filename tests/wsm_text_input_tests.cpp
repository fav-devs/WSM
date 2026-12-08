#include "wsm/text_input.hpp"
#include <iostream>

using namespace wsm::runtime::text;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static bool ks(char32_t c, const char* q, bool shift) { KeyStroke k; return us_keystroke(c, k) && k.qcode == q && k.shift == shift; }

int main() {
    CHECK(ks(U'a', "a", false)); CHECK(ks(U'Z', "z", true)); CHECK(ks(U'7', "7", false));
    CHECK(ks(U'!', "1", true)); CHECK(ks(U'@', "2", true)); CHECK(ks(U')', "0", true)); CHECK(ks(U'(', "9", true));
    CHECK(ks(U'-', "minus", false)); CHECK(ks(U'_', "minus", true)); CHECK(ks(U'+', "equal", true));
    CHECK(ks(U'{', "bracket_left", true)); CHECK(ks(U'|', "backslash", true)); CHECK(ks(U'"', "apostrophe", true));
    CHECK(ks(U'<', "comma", true)); CHECK(ks(U'>', "dot", true)); CHECK(ks(U'?', "slash", true)); CHECK(ks(U'~', "grave_accent", true));
    CHECK(ks(U' ', "spc", false)); CHECK(ks(U'\n', "ret", false)); CHECK(ks(U'\r', "ret", false)); CHECK(ks(U'\t', "tab", false));
    // Every printable ASCII character is typeable on a US layout.
    for (char32_t c = 0x20; c < 0x7F; ++c) { KeyStroke k; CHECK(us_keystroke(c, k)); }
    // Not typeable: other control characters, non-ASCII, emoji.
    for (char32_t c : {char32_t{0x01}, char32_t{0x08}, char32_t{0x7F}, U'é', U'€', U'中', char32_t{0x1F600}}) { KeyStroke k; CHECK(!us_keystroke(c, k)); }

    auto ev = stroke_events({"a", true});
    CHECK(ev.size() == 4);
    CHECK(ev[0].find("\"down\":true") != std::string::npos && ev[0].find("\"data\":\"shift\"") != std::string::npos);
    CHECK(ev[1].find("\"down\":true") != std::string::npos && ev[1].find("\"data\":\"a\"") != std::string::npos);
    CHECK(ev[2].find("\"down\":false") != std::string::npos);
    CHECK(ev[3].find("\"down\":false") != std::string::npos && ev[3].find("shift") != std::string::npos);
    CHECK(stroke_events({"a", false}).size() == 2);

    auto p = plan_text("Hi!\n");                      // H(shift) i !(shift) Enter
    CHECK(p.all_keys && p.events.size() == 4 + 2 + 4 + 2);
    CHECK(!plan_text("caf\xC3\xA9").all_keys);         // é
    CHECK(!plan_text("a\xF0\x9F\x98\x80").all_keys);   // emoji: whole run goes to the helper, order preserved
    CHECK(plan_text("").all_keys && plan_text("").events.empty());

    auto cps = utf8_to_codepoints("a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
    CHECK(cps.size() == 4 && cps[1] == 0xE9 && cps[2] == 0x20AC && cps[3] == 0x1F600);
    CHECK(utf8_to_codepoints("\xC3").size() == 1 && utf8_to_codepoints("\xC3")[0] == 0xFFFD);    // truncated
    CHECK(utf8_to_codepoints("\xFF")[0] == 0xFFFD);

    CHECK(base64("") == ""); CHECK(base64("f") == "Zg=="); CHECK(base64("fo") == "Zm8="); CHECK(base64("foo") == "Zm9v");
    CHECK(base64("foobar") == "Zm9vYmFy"); CHECK(base64("\xC3\xA9") == "w6k=");

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "text input mapping (US keys, shift, planning, UTF-8, base64) verified.\n";
}
