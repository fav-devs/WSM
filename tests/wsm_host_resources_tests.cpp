#include "wsm/host_resources.hpp"
#include <iostream>
using namespace wsm::runtime::hostres;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)
int main() {
    Mode m;
    CHECK(parse_mode("Low", m) && m == Mode::Low); CHECK(parse_mode("\"unlimited\"\n", m) && m == Mode::Unlimited);
    CHECK(parse_mode(" balanced ", m) && m == Mode::Balanced); CHECK(!parse_mode("turbo", m) && !parse_mode("", m));
    CHECK(std::string(mode_name(Mode::Low)) == "low");
    // plans
    CHECK(plan_for(Mode::Unlimited, true) == plan_for(Mode::Unlimited, false) && plan_for(Mode::Unlimited, true).cap_pct_of_vcpus == 0);
    CHECK(plan_for(Mode::Balanced, false).cap_pct_of_vcpus == 0 && !plan_for(Mode::Balanced, false).eco_qos);
    CHECK(plan_for(Mode::Balanced, true).priority == Priority::BelowNormal && plan_for(Mode::Balanced, true).eco_qos);
    for (Mode each : {Mode::Balanced, Mode::Low, Mode::Unlimited})                                                 // a cap or idle priority stalls the guest
        for (bool bg : {false, true}) CHECK(plan_for(each, bg).cap_pct_of_vcpus == 0 && plan_for(each, bg).priority != Priority::Idle);
    CHECK(plan_for(Mode::Low, false).priority == Priority::BelowNormal && plan_for(Mode::Low, true).eco_qos);
    { Startup s;                                                                                                   // full speed until the desktop has settled
      CHECK(s.starting(1000, false) && s.starting(600000, false) && s.starting(700000, true));
      CHECK(s.starting(819999, false) && !s.starting(820000, true) && !s.starting(900000, false));
      s.reset(); CHECK(s.starting(900000, false) && !s.starting(900000 + Startup::kGiveUpMs, false)); }
    // job rate: 4 vCPUs on a 16 thread host, 50 % of the VM = 2 cores = 12.5 % of the host = 1250
    CHECK(job_cpu_rate(50, 4, 16) == 1250); CHECK(job_cpu_rate(100, 4, 16) == 2500);
    CHECK(job_cpu_rate(0, 4, 16) == 0); CHECK(job_cpu_rate(50, 16, 8) == 5000);         // more vCPUs than cores: capped at the host
    CHECK(job_cpu_rate(1, 1, 64) >= 1); CHECK(job_cpu_rate(500, 64, 8) == 10000);
    // governor
    { Governor g(3);
      CHECK(!g.tick(false, 0.1, 1.0)); CHECK(!g.tick(false, 0.1, 1.0)); CHECK(g.tick(false, 0.1, 1.0));            // 3 quiet ticks
      CHECK(g.tick(false, 0.5, 1.0));                                                                              // still background
      CHECK(!g.tick(true, 0.5, 1.0));                                                                              // a Mac window got focus
      CHECK(!g.tick(false, 0.1, 1.0));                                                                             // counting restarts
      CHECK(!g.background()); }
    { Governor g(2); g.tick(false, 0.0, 2.0); CHECK(g.tick(false, 0.0, 2.0));
      CHECK(g.tick(false, 1.7, 2.0)); CHECK(!g.tick(false, 1.9, 2.0));                                              // busy guest: leave background
      CHECK(!g.tick(false, 1.9, 2.0)); }                                                                          // and not quiet, so no re-entry
    { Governor g(2); g.tick(false, 0.9, 1.0); g.tick(false, 0.1, 1.0); CHECK(!g.background()); g.tick(false, 0.1, 1.0); CHECK(g.background()); }
    // background by input: an unwatched macOS never gets under the cap-sized floor, so CPU use must not decide it
    CHECK(plan_for(Mode::Balanced, true).cap_pct_of_vcpus == 0);                                                   // never hard-caps: that stalls the guest
    { Governor g(5);
      CHECK(!g.tick(false, 2.3, 1.5, 10 * 1000));                                                                  // typed 10 s ago
      CHECK(g.tick(false, 2.3, 1.5, 91 * 1000));                                                                   // 91 s quiet: background despite high use
      CHECK(g.tick(false, 1.5, 1.5, 120 * 1000));                                                                  // pinned at the cap: stays
      CHECK(!g.tick(false, 1.5, 1.5, 500));                                                                        // typed: full speed at once
      CHECK(!g.tick(false, 0.1, 1.5, 500)); CHECK(!g.background());
      CHECK(!g.tick(true, 2.3, 1.5, 999999)); }                                                                    // focused window beats the quiet clock
    if (!failures) std::cout << "wsm_host_resources_tests: all passed\n";
    return failures ? 1 : 0;
}
