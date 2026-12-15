#pragma once
// Minimal test harness shared by the tests in tests/bus (same style as the other wsm_*_tests: CHECK + exit code).
#include <cstdio>
#include <iostream>
#include <type_traits>
inline int g_failures = 0;
template <class T> auto test_show(const T& v) {
    if constexpr (std::is_arithmetic_v<T>) return +v;
    else if constexpr (std::is_enum_v<T>) return +static_cast<std::underlying_type_t<T>>(v);
    else return v;
}
#define CHECK(c) do { if (!(c)) { std::cerr << __FILE__ << ":" << __LINE__ << ": FAIL: " #c "\n"; ++g_failures; } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) { std::cerr << __FILE__ << ":" << __LINE__ << ": FAIL: " #a " == " #b " (" << test_show(_a) << " vs " << test_show(_b) << ")\n"; ++g_failures; } } while (0)
inline int finish(const char* name) {
    if (!g_failures) std::cout << name << ": all passed\n";
    else std::cout << name << ": " << g_failures << " failure(s)\n";
    return g_failures ? 1 : 0;
}
