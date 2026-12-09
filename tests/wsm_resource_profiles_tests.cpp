#include "wsm/resource_profiles.hpp"
#include <iostream>

using namespace wsm::runtime::profiles;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    // ---- limits: never below 4096 MiB / 2 CPUs, never above host RAM/2 or cores-1
    { auto l = host_limits(32768, 16); CHECK(l.max_cpus == 15 && l.max_mib == 16384 && l.min_cpus == 2 && l.min_mib == 4096); }
    { auto l = host_limits(8192, 4);   CHECK(l.max_cpus == 3 && l.max_mib == 4096); }
    { auto l = host_limits(4096, 2);   CHECK(l.max_cpus == 2 && l.max_mib == 4096); }      // tiny PC: the floor wins
    { auto l = host_limits(16384, 6);  CHECK(l.max_cpus == 5 && l.max_mib == 8192); }
    { auto l = host_limits(16000, 8);  CHECK(l.max_mib == 7936); }                          // 8000 -> 256 MiB steps
    { auto l = host_limits(32768, 16);
      CHECK(clamp({1, 1024}, l) == Size({2, 4096}));
      CHECK(clamp({64, 999999}, l) == Size({15, 16384}));
      CHECK(clamp({4, 6200}, l) == Size({4, 6144}));                                         // rounded down to 256 MiB
      CHECK(clamp({5, 10240}, l) == Size({5, 10240})); }

    // ---- identify / at_least
    Config c;
    CHECK(std::string(identify({3, 6144}, c)) == "lean" && std::string(identify({5, 10240}, c)) == "desktop" && std::string(identify({4, 5120}, c)) == "custom");
    CHECK(at_least({6, 12288}, c.desktop) && !at_least({3, 6144}, c.desktop) && !at_least({8, 8192}, c.desktop));

    // ---- which size the next cold start uses
    Size out{};
    CHECK(!size_for_start(c, false, {3, 6144}, out));                          // disabled, no backup: vm.toml untouched
    c.enabled = true;
    CHECK(size_for_start(c, false, {4, 5120}, out) && out == c.lean);          // enabled: lean by default
    CHECK(!size_for_start(c, false, {3, 6144}, out));                          // already lean: nothing to write
    CHECK(size_for_start(c, true, {3, 6144}, out) && out == c.desktop);        // Desktop mode requested
    c.enabled = false; c.has_original = true; c.original = {4, 5120};
    CHECK(size_for_start(c, false, {3, 6144}, out) && out == Size({4, 5120})); // turned off: the user's values come back
    CHECK(!size_for_start(c, false, {4, 5120}, out));

    // ---- JSON
    Config d;
    std::string err;
    CHECK(merge_json("{\"enabled\":true}", d, err) && d.enabled && d.lean == Size({3, 6144}));       // partial update keeps the rest
    CHECK(merge_json("{ \"lean\": {\"cpus\": 2, \"memory_mib\": 4096}, \"desktop\":{\"cpus\":6,\"memory_mib\":12288} }", d, err));
    CHECK(d.enabled && d.lean == Size({2, 4096}) && d.desktop == Size({6, 12288}));
    CHECK(merge_json("{\"original\":{\"cpus\":4,\"memory_mib\":5120}}", d, err) && d.has_original && d.original == Size({4, 5120}));
    CHECK(merge_json("{\"enabled\":false}", d, err) && !d.enabled);
    CHECK(!merge_json("{\"enabled\":\"yes\"}", d, err));
    CHECK(!merge_json("nonsense", d, err));
    // round trip
    Config e;
    CHECK(merge_json(config_json(d), e, err) && e.enabled == d.enabled && e.lean == d.lean && e.desktop == d.desktop && e.has_original && e.original == d.original);
    CHECK(config_json(Config{}) == "{\"enabled\":false,\"lean\":{\"cpus\":3,\"memory_mib\":6144},\"desktop\":{\"cpus\":5,\"memory_mib\":10240}}");

    CHECK(describe({3, 6144}) == "6 GB, 3 CPUs" && describe({5, 10240}) == "10 GB, 5 CPUs" && describe({4, 5632}) == "5.5 GB, 4 CPUs");

    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "resource profiles: limits, clamping, start-size selection and JSON verified.\n";
}
