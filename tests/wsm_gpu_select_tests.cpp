#include "wsm/gpu_select.hpp"
#include <iostream>
using namespace wsm::runtime::gpu;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    { auto i = parse_vendor_device("1002:731f"); CHECK(i && i->vendor == 0x1002 && i->device == 0x731f); }
    { auto i = parse_vendor_device(" 10DE:2503 "); CHECK(i && format_vendor_device(*i) == "10de:2503"); }
    { auto i = parse_vendor_device("0x1002:0x731F"); CHECK(i && i->device == 0x731f); }
    CHECK(!parse_vendor_device(""));
    CHECK(!parse_vendor_device("1002"));
    CHECK(!parse_vendor_device("1002:"));
    CHECK(!parse_vendor_device(":731f"));
    CHECK(!parse_vendor_device("1002:731f:1"));
    CHECK(!parse_vendor_device("12345:1"));
    CHECK(!parse_vendor_device("zzzz:1"));
    CHECK(!parse_vendor_device("0000:0001"));
    bool ok = false;
    CHECK(!env_value_for("", ok) && ok);
    CHECK(!env_value_for("Auto", ok) && ok);
    { auto v = env_value_for("1002:731F", ok); CHECK(ok && v && *v == "1002:731f"); }
    CHECK(!env_value_for("radeon", ok) && !ok);
    CHECK(!experimental({0x10de, 0x2503}) && experimental({0x1002, 0x731f}));
    return failures ? 1 : 0;
}
