// The PC's time zone handed to macOS: Windows names to IANA names, and what may reach a guest shell.
#include "wsm/host_timezone.hpp"

#include <cstdio>

using namespace wsm::runtime;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

int main() {
    CHECK(valid_timezone_name("Asia/Bangkok"));
    CHECK(valid_timezone_name("America/Argentina/Buenos_Aires"));
    CHECK(valid_timezone_name("Etc/GMT+12"));
    CHECK(!valid_timezone_name(""));
    CHECK(!valid_timezone_name("/etc/passwd"));
    CHECK(!valid_timezone_name("-x"));
    CHECK(!valid_timezone_name("../../etc"));
    CHECK(!valid_timezone_name("Asia/Bangkok; reboot"));
    CHECK(!valid_timezone_name("$(reboot)"));

    // The country picks the city within a Windows zone.
    CHECK(iana_timezone(L"SE Asia Standard Time", "TH") == "Asia/Bangkok");
    CHECK(iana_timezone(L"SE Asia Standard Time", "") == "Asia/Bangkok");
    CHECK(iana_timezone(L"SE Asia Standard Time", "ID") == "Asia/Jakarta");
    CHECK(iana_timezone(L"Pacific Standard Time", "US") == "America/Los_Angeles");
    CHECK(iana_timezone(L"No Such Time", "TH").empty());
    CHECK(iana_timezone(L"", "TH").empty());

    const std::string here = host_timezone();
    CHECK(here.empty() || valid_timezone_name(here));
    std::printf("this PC: %s\n", here.c_str());

    CHECK(guest_timezone_command("Asia/Bangkok").find("z=Asia/Bangkok;") != std::string::npos);
    CHECK(guest_timezone_command("a b").empty());
    CHECK(guest_timezone_command("").empty());

    if (!failures) std::printf("host timezone: all checks passed\n");
    return failures ? 1 : 0;
}
