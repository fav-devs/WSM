#include "wsm/busy_leases.hpp"
#include "wsm/runtime_idle.hpp"
#include <iostream>
using namespace wsm::runtime;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main() {
    BusyLeases b;
    CHECK(!b.active(0));
    CHECK(b.json(0) == "{\"busy\":false,\"leases\":[]}");
    // take, renew, run out
    CHECK(b.renew("build-42", "wsm build notes", 120000, 1000));
    CHECK(b.active(1000) && b.active(120999) && !b.active(121000));
    CHECK(b.renew("build-42", "wsm build notes", 120000, 2000));
    CHECK(b.renew("build-42", "wsm build notes", 120000, 100000));   // renewed before it ran out
    CHECK(b.active(219999) && !b.active(220000));
    // release
    CHECK(b.renew("x", "", 60000, 0) && b.active(1) && b.renew("x", "", 0, 2) && !b.active(3));
    CHECK(b.renew("never-held", "", 0, 0));   // releasing what isn't held is fine
    // ttl clamped: at least 1 s, at most 30 minutes
    CHECK(b.renew("short", "", 5, 0) && b.active(999) && !b.active(1000));
    CHECK(b.renew("long", "", 24LL * 3600 * 1000, 0) && b.active(BusyLeases::kMaxTtlMs - 1) && !b.active(BusyLeases::kMaxTtlMs));
    // bad ids
    CHECK(!b.renew("", "", 1000, 0) && !b.renew("a b", "", 1000, 0) && !b.renew("a\"b", "", 1000, 0) && !b.renew(std::string(65, 'a'), "", 1000, 0));
    // room for kMaxLeases, renewals still work when full
    BusyLeases full;
    for (size_t i = 0; i < BusyLeases::kMaxLeases; ++i) CHECK(full.renew("l" + std::to_string(i), "", 60000, 0));
    CHECK(!full.renew("one-more", "", 60000, 0) && full.renew("l3", "", 60000, 10));
    CHECK(full.list(0).size() == BusyLeases::kMaxLeases);
    // JSON: reasons are cleaned, ages and expiries in seconds
    BusyLeases j;
    j.renew("build-7", "wsm build \"notes\"\n", 120000, 0);
    CHECK(j.json(61000) == "{\"busy\":true,\"leases\":[{\"id\":\"build-7\",\"reason\":\"wsm build ?notes??\",\"age_s\":61,\"expires_in_s\":59}]}");
    // the idle rule: a lease is "busy", so the runtime is not idle
    CHECK(runtime_idle_ready(true, true, 0, false, 200000));
    CHECK(!runtime_idle_ready(true, true, 0, j.active(61000), 200000));
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_busy_leases_tests: ok\n";
    return 0;
}
