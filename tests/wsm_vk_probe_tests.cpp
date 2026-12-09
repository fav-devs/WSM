#include "wsm/host_probe.hpp"
#include <windows.h>
#include <iostream>

using namespace wsm::core;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

int main(int argc, char** argv) {
    int rc = 0;
    if (run_vulkan_probe_child(argc, argv, rc)) return rc;   // this exe doubles as the probe child

    // result line round trip
    GpuAdapterInfo a{};
    a.name = "AMD Radeon RX 5700"; a.vendor_id = 0x1002; a.device_id = 0x731f;
    a.vulkan_supported = true; a.vulkan_api_major = 1; a.vulkan_api_minor = 4; a.vulkan_api_patch = 315; a.ext_external_memory_win32 = true;
    GpuAdapterInfo b{};
    CHECK(parse_vulkan_probe_line(format_vulkan_probe_line(a), b));
    CHECK(b.name == a.name && b.vendor_id == 0x1002 && b.device_id == 0x731f && b.vulkan_api_minor == 4 && b.vulkan_api_patch == 315);
    CHECK(b.ext_external_memory_win32 && !b.ext_external_semaphore_win32);
    GpuAdapterInfo c{};
    CHECK(!parse_vulkan_probe_line("", c) && !c.vulkan_supported);
    CHECK(!parse_vulkan_probe_line("garbage 1 2 3", c));
    CHECK(!parse_vulkan_probe_line("WSMVK1 0 0 0 1 1 0 0 x", c));   // api 0 = nothing probed

    // A crashing driver in the child must not take the caller down.
    SetEnvironmentVariableA("WSM_TEST_VK_PROBE_CRASH", "1");
    GpuAdapterInfo g = probe_primary_gpu();
    CHECK(!g.vulkan_supported);   // survived, and no Vulkan info
    SetEnvironmentVariableA("WSM_TEST_VK_PROBE_CRASH", nullptr);

    // Without the crash the probe still answers (a PC with no Vulkan answers "not supported", also fine).
    GpuAdapterInfo h = probe_primary_gpu();
    std::cout << "vulkan_supported=" << h.vulkan_supported << " gpu=" << h.name << "\n";
    return failures ? 1 : 0;
}
