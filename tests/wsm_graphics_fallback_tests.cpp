#include "wsm/graphics_fallback.hpp"
#include "wsm/setup_messages.hpp"
#include <iostream>

using namespace wsm::runtime;

#define CHECK(c) do { if (!(c)) { std::cerr << "line " << __LINE__ << ": " #c "\n"; return __LINE__; } } while (0)

int main() {
    // Lines as reported in #147 and #184 (AMD) and #193 (Intel Iris Xe).
    const std::string lost =
        "reims-vgpu: the rt platform's device on AMD Radeon(TM) Graphics (1002:164e) was lost at vkQueueSubmit2 "
        "(ERROR_DEVICE_LOST), with 2 command buffers committed and not complete: every command buffer fails from here on, "
        "and nothing makes the device again (rt-device-lost)\n"
        "reims-vgpu WARN reims_vgpu_vulkan::rt_swapchain: rt's device is lost, which nothing makes again\n";
    const std::string floor =
        "reims-vgpu: MTLCreateSystemDefaultDevice: metal2vulkan-runtime refused it (Intel(R) Iris(R) Xe Graphics: the device "
        "is below the runtime's floor: it lacks VkPhysicalDeviceFeatures.shaderInt64); refused (rt-refused-no-device)\n"
        "reims-graphics-pci: rvg_graphics_device_create: the host refused memory, a pipe, a thread or a GPU device\n";
    CHECK(gpu_fault_in_log(lost) == GpuFault::DeviceLost);
    CHECK(gpu_fault_in_log(floor) == GpuFault::BelowFloor);
    CHECK(gpu_fault_in_log("Unable to find a Vulkan driver\n") == GpuFault::NoVulkan);
    // #250: Intel UHD 630's driver faults on a graphics thread and QEMU ends.
    const std::string crash = "reims-vgpu: rt-diag imageblock first: formats [90, 65] samples 1: 8 bytes\n"
        "reims-vgpu: exception 0xc0000005 at igvk64.dll+0x5cfab9 (an access violation, a read of 0x0000000000000068), thread 2272; "
        "the process ends unless a handler takes it\n"
        "reims-vgpu: exception 0xc0000005 at igvk64.dll+0x5cfab9: called from igvk64.dll+0x5c42dd\n"
        "reims-vgpu: rt-diag imageblock first: formats [80, 65] samples 1: 8 bytes\n";
    CHECK(gpu_fault_in_log(crash) == GpuFault::DriverCrash);
    CHECK(gpu_fault_in_log("reims-vgpu: exception 0xc0000005 at igvk64.dll+0x1: called from x\n") == GpuFault::None);
    CHECK(gpu_action(GpuFault::DriverCrash, 1, false) == GpuAction::RestartOnGpu);
    CHECK(gpu_action(GpuFault::DriverCrash, 2, false) == GpuAction::UseCompatible);
    // #246: GeForce GTX 1070, refused by the translator at start.
    CHECK(gpu_fault_in_log("reims-vgpu: MTLCreateSystemDefaultDevice: metal2vulkan-runtime refused it (the translator refused it: "
                           "InvalidDescriptor(DeviceDescription { detail: _ })); refused (rt-refused-translation)\n") == GpuFault::BelowFloor);
    CHECK(gpu_fault_in_log("WHPX: unknown msr 0xe7\nreims-vgpu INFO pool: 16088 MiB\n") == GpuFault::None);
    CHECK(gpu_fault_in_log("") == GpuFault::None);
    CHECK(gpu_fault_in_log(floor + lost) == GpuFault::DeviceLost);   // the newest wins
    CHECK(std::string(gpu_fault_name(GpuFault::BelowFloor)) == "below-floor");

    // What to do: restart once, then compatible graphics; macOS 27 never leaves the GPU.
    CHECK(gpu_action(GpuFault::None, 0, false) == GpuAction::Nothing);
    CHECK(gpu_action(GpuFault::DeviceLost, 1, false) == GpuAction::RestartOnGpu);
    CHECK(gpu_action(GpuFault::DeviceLost, 2, false) == GpuAction::UseCompatible);
    CHECK(gpu_action(GpuFault::DeviceLost, 1, true) == GpuAction::RestartOnGpu);
    CHECK(gpu_action(GpuFault::DeviceLost, 3, true) == GpuAction::RestartOnGpu);
    CHECK(gpu_action(GpuFault::DeviceLost, 4, true) == GpuAction::StopMacos);   // never left on a lost GPU (#225)
    // The log keeps a loss until QEMU restarts, so one QEMU process is one loss however often it is
    // read (counted again every 15 s, a macOS slow to shut down was ended by force, #225).
    auto l = count_gpu_loss("", 1000, 41);
    CHECK(l.losses == 1 && l.counted);
    l = count_gpu_loss(gpu_losses_text(l), 1105, 41);
    CHECK(l.losses == 1 && !l.counted);
    l = count_gpu_loss(gpu_losses_text(l), 1300, 42);    // restarted, and lost again
    CHECK(l.losses == 2 && l.counted);
    CHECK(count_gpu_loss(gpu_losses_text(l), 1300 + 25 * 3600, 43).losses == 1);   // a day later
    CHECK(count_gpu_loss("1 1000\n", 1100, 42).losses == 2);    // as 0.2.8 wrote it
    CHECK(count_gpu_loss("1 1000\n", 1100, 0).counted);
    CHECK(!qemu_memory_runaway(2715, 16 * 1024));        // normal
    CHECK(qemu_memory_runaway(44000, 16 * 1024));        // #225
    CHECK(!qemu_memory_runaway(20000, 64 * 1024));       // 45% of 64 GB
    CHECK(qemu_memory_runaway(30000, 64 * 1024));
    CHECK(gpu_action(GpuFault::BelowFloor, 0, false) == GpuAction::UseCompatible);
    CHECK(gpu_action(GpuFault::BelowFloor, 0, true) == GpuAction::TellUser);
    CHECK(gpu_action(GpuFault::NoVulkan, 0, false) == GpuAction::TellUser);

    // vm.toml as reims-ctl writes it.
    const std::string toml =
        "name = \"wsm-default\"\r\ncpus = 4\r\nextra_args = [\r\n    \"-vnc\",\r\n]\r\ngraphics = \"reims-vgpu\"\r\n\r\n"
        "[display]\r\nresolution = \"1920x1080\"\r\n\r\n[logs]\r\nenabled = false\r\nlevel = \"info\"\r\n\r\n[q35]\r\n"
        "graphics = \"not-this-one\"\r\n";
    CHECK(toml_graphics(toml) == "reims-vgpu");
    CHECK(toml_graphics("graphics = \"vmware-svga\"\n") == "vmware-svga");
    CHECK(toml_graphics("graphics_extra = \"x\"\n") == "reims-vgpu");
    CHECK(toml_graphics("[q35]\ngraphics = \"vmware-svga\"\n") == "reims-vgpu");   // only the top level
    CHECK(!toml_logs_enabled(toml));
    CHECK(toml_logs_enabled("[logs]\nenabled = true\nlevel = \"warn\"\n"));
    CHECK(!toml_logs_enabled("[audio]\nenabled = true\n[logs]\nlevel = \"warn\"\n"));

    // Memory hints: AMD and Intel integrated GPUs with little memory of their own.
    CHECK(gpu_memory_hint(0x1002, 512ull << 20).find("UMA Frame Buffer Size") != std::string::npos);
    CHECK(gpu_memory_hint(0x1002, 512ull << 20).find("512 MB") != std::string::npos);
    CHECK(gpu_memory_hint(0x8086, 128ull << 20).find("DVMT") != std::string::npos);
    CHECK(gpu_memory_hint(0x1002, 4096ull << 20).empty());
    CHECK(gpu_memory_hint(0x10de, 512ull << 20).empty());
    CHECK(gpu_memory_hint(0x1002, 0).empty());
    // Setup messages from what reims-ctl printed (#196, #181).
    using wsm::runtime::create_failure_text;
    CHECK(create_failure_text("reims-ctl: fetch https://swscan.apple.com/content/catalogs/x.sucatalog.gz: timeout: connect")
              .find("Apple's download server") != std::string::npos);
    CHECK(create_failure_text("reims-ctl: https://github.com/acidanthera/OpenCorePkg/releases/download/1.0.8/OpenCore-1.0.8-RELEASE.zip: timeout: connect (gave up)")
              .find("OpenCore from GitHub") != std::string::npos);
    CHECK(create_failure_text("write: No space left on device").find("full") != std::string::npos);
    CHECK(create_failure_text("something else").find("Save a diagnostic report") != std::string::npos);
    // #284: Smart App Control refused reims-util.exe.
    CHECK(create_failure_text("reims-ctl: run C:\\MACOS\\WSM\\cache\\cargo\\bin\\reims-util.exe: An Application Control "
                              "policy has blocked this file. (os error 4551)")
              .find("Smart App Control") != std::string::npos);
    CHECK(wsm::runtime::blocked_by_windows_text("all fine").empty());
    CHECK(wsm::runtime::vulkan_below_floor(true, 1, 1) && wsm::runtime::vulkan_below_floor(true, 1, 2));
    CHECK(!wsm::runtime::vulkan_below_floor(true, 1, 3) && !wsm::runtime::vulkan_below_floor(true, 1, 4) &&
          !wsm::runtime::vulkan_below_floor(false, 0, 0));
    CHECK(wsm::runtime::usable_installer_name("macOS-Tahoe-26.7.3-25G342-offline-installer.img"));
    CHECK(!wsm::runtime::usable_installer_name("macOS-Tahoe-26.7.3-25G342-offline-installer.img.part"));
    CHECK(!wsm::runtime::usable_installer_name("InstallAssistant.img") && !wsm::runtime::usable_installer_name("-offline-installer.img"));
    std::cout << "ok\n";
    return 0;
}
