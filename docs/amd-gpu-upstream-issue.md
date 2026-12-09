**Title:** Device lost (GPU page fault, READ_INVALID) on the first draw on AMD Radeon RX 5700 (Navi10, Windows, AMD proprietary 25.10.30.02); NVIDIA RTX 3060 works

Host: Windows 11 26200. QEMU 11 with reims-graphics-pci, reims-vgpu 3731afd9b13416a24f74ec27a90b3913aef2dcc0-dirty on metal2vulkan 0b0ac58eb0f69ed3b37007fbdf3b135a46f90699. Guest macOS 26 (OpenCore).
GPUs: NVIDIA RTX 3060 (10de:2503, 610.88) works. AMD RX 5700 (1002:731f, Vulkan 1.4.315, "AMD proprietary driver 25.10.30.02") selected with MESA_VK_DEVICE_SELECT=1002:731f.

Symptom: macOS boots and sees "AMD Radeon RX 5700, 8 GB, Metal 3", but the display never initializes (blank scanout, per-window captures white/black).

Log (REIMS_VGPU_LOG=debug):
```
pipeline 0x10000000030: render colors [0:80] depth 0 stencil 0 samples 1 vertex [b0 24/1/1, a0 29@0 b0, a1 29@8 b0, a2 28@16 b0]
  functions vertex k920cc8f6bb6f82e7 fragment k931aef79a095bfb8   (82c39211aaf91362.metallib UberCompositeVertex/UberCompositeFragment)
vkCreateGraphicsPipelines failed: The logical device has been lost
the rt platform's device on AMD Radeon RX 5700 was lost at vkQueueSubmit2 (ERROR_DEVICE_LOST) (rt-device-lost)
device faulted: "GPU fault", access READ_INVALID 0x203788000 precision 0x1000: in no live object, no mapped block, no released range
  (nearest above: buffer 0x10000000029 at 0x301380000)
command buffer 0x10000000031: lost in flight; binds buffers 0x10000000033, 0x10000000036; no useResource/useHeap
every later command buffer: DeviceLost { in_flight: false }
```
Differences on this device vs the RTX 3060 as the runtime logs them: subgroup 64 (not pinnable) vs 32, compute shared 32768 vs 49152, buffer alignment 16 vs 64, no present fences (no swapchain_maintenance1), no pipeline_robustness, no fragment_shader_barycentric, no linear_color_attachment. Extension lists attached (`vulkaninfo`).
Is the buffer-address path assuming 32-wide subgroups or 64-byte alignment? Is pipeline_robustness needed to make an OOB read harmless? Happy to test builds.

Attach: docs/amd-gpu.md capability tables and the first ~200 lines of the qemu log with the lines above (amd-live-qemu.log).
