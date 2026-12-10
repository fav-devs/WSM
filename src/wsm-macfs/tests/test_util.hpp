#pragma once
// Minimal test helpers for the wsm-macfs tests (no framework: each test is a function, main() runs them in order).
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace t {
inline int& failures() { static int n = 0; return n; }
inline void fail(const char* file, int line, const std::string& what) {
    std::fprintf(stderr, "  FAIL %s:%d: %s\n", file, line, what.c_str());
    ++failures();
}
struct Case { const char* name; std::function<void()> fn; };
inline std::vector<Case>& cases() { static std::vector<Case> v; return v; }
struct Reg { Reg(const char* n, std::function<void()> f) { cases().push_back({n, std::move(f)}); } };
inline int run_all(int argc, char** argv) {
    for (auto& c : cases()) {
        if (argc > 1 && std::strstr(c.name, argv[1]) == nullptr) continue;
        const int before = failures();
        const auto t0 = std::chrono::steady_clock::now();
        c.fn();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "%s %s (%lld ms)\n", failures() == before ? "ok  " : "FAIL", c.name, (long long)ms);
    }
    std::fprintf(stderr, failures() ? "%d check(s) failed\n" : "all passed\n", failures());
    return failures() ? 1 : 0;
}

// A temporary directory removed at the end of the scope.
struct TempDir {
    std::filesystem::path p;
    TempDir() {
        char tmpl[] = "/tmp/wsm-macfs-test-XXXXXX";
        const char* d = mkdtemp(tmpl);
        if (!d) std::abort();
        p = d;
    }
    ~TempDir() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    std::string str() const { return p.string(); }
};

// Sticky auto-reset event (like a Windows auto-reset event).
struct Event {
    std::mutex m;
    std::condition_variable cv;
    bool set = false;
    void signal() { { std::lock_guard<std::mutex> g(m); set = true; } cv.notify_all(); }
    void wait(uint32_t ms) {
        std::unique_lock<std::mutex> g(m);
        cv.wait_for(g, std::chrono::milliseconds(ms), [&] { return set; });
        set = false;
    }
};
}  // namespace t

#define TEST(name) static void name(); static t::Reg reg_##name(#name, name); static void name()
#define CHECK(c) do { if (!(c)) t::fail(__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (!(_a == _b)) \
    t::fail(__FILE__, __LINE__, std::string(#a " == " #b " (") + std::to_string((long long)_a) + " vs " + std::to_string((long long)_b) + ")"); } while (0)
#define TEST_MAIN() int main(int argc, char** argv) { return t::run_all(argc, argv); }
