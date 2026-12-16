#include "wsm/guest_drop.hpp"
#include <iostream>
using namespace wsm::runtime::guestdrop;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    CHECK(guest_path_of_windows(L"C:\\Users\\me\\a b.txt") == "$HOME/Windows/C/Users/me/a b.txt");
    CHECK(guest_path_of_windows(L"d:/x/") == "$HOME/Windows/D/x");
    CHECK(guest_path_of_windows(L"D:\\") == "$HOME/Windows/D");
    CHECK(guest_path_of_windows(L"\\\\server\\share\\f").empty() && guest_path_of_windows(L"\\\\?\\C:\\f").empty() && guest_path_of_windows(L"relative").empty());
    CHECK(guest_path_of_windows(L"C:\\Users\\\u00e9\\f.txt") == "$HOME/Windows/C/Users/\xc3\xa9/f.txt");
    CHECK(dq_home("$HOME/Windows/C/a b") == "\"$HOME/Windows/C/a b\"");
    CHECK(dq_home("$HOME/a\"$(rm -rf)`x`\\") == "\"$HOME/a\\\"\\$(rm -rf)\\`x\\`\\\\\"");   // nothing but the leading $HOME stays live
    CHECK(safe_name("my file (1).txt") == "my_file__1_.txt" && safe_name("").empty());
    { auto p = screen_point(100, 80, 25, 30); CHECK(p.x == 125 && p.y == 110); }
    { auto c = dropper_command(125, 110, {"$HOME/Windows/C/a b.txt", "$HOME/Downloads/WSM/x.png"});
      CHECK(c.find("/bin/launchctl asuser \"$(id -u)\" \"$D\" 125 110 \"$HOME/Windows/C/a b.txt\" \"$HOME/Downloads/WSM/x.png\"; else (exit 66); fi") != std::string::npos);
      CHECK(c.rfind("D=\"$HOME/Library/Caches/WSM/wsm_dropper\";", 0) == 0); }
    CHECK(kNoDropper == 66);
    if (!failures) std::cout << "wsm_guest_drop_tests: all passed\n";
    return failures ? 1 : 0;
}
