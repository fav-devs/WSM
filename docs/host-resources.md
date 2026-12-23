# Host resource usage (live CPU cap and priority for macOS)

Setting: Manager > Resources > Performance > Host resource usage. `runtime\config\host-usage` holds `balanced` (default), `low` or `unlimited`.
API: `GET/POST /api/settings/host-usage` (body: the mode name). It is applied to `qemu-system-x86_64.exe` **live**: nothing restarts,
nothing in `vm.toml` or the QEMU command line changes.

| Mode | While a Mac window is in use | In the background (no Mac window focused and the VM quiet) |
|---|---|---|
| Balanced | no cap, normal priority | below-normal priority, EcoQoS |
| Low | below-normal priority | below-normal priority, EcoQoS |
| Unlimited | no limits | no limits |

While macOS starts, and for 2 minutes after its desktop is up, there are no limits in any mode. No mode has a hard CPU cap: a cap
below what macOS wants stalls it instead of slowing it down (SSH and window answers time out), and it stays on QEMU when wsmd ends.
The cap code below is kept and tested, but no mode uses it.

How: a job object per QEMU process with `JobObjectCpuRateControlInformation` (hard cap; the rate is measured against all host
logical processors, so it is scaled: `share = vCPUs / host logical processors`), `SetPriorityClass`, and
`SetProcessInformation(ProcessPowerThrottling)` for EcoQoS. QEMU normally already sits in wsmd's child job; Windows 8+ nests the new job
(tested below). If Windows refuses, the priority and EcoQoS still apply and the API reports `cpu_cap_supported:false`.

Background detection (`hostres::Governor`, pure): "no Mac window focused" = the foreground window belongs to wsmd (the compositor's and
Mac Desktop's windows live there). "Quiet" = QEMU used under 0.4 cores for 5 ticks (2 s each). It leaves the background at once on
focus, or when the VM wants 90 % of the background cap (a build or download is running), and then does not re-enter until quiet again.
A paused VM has nothing to limit.

Tests: `wsm_host_resources_tests` (policy, job rate arithmetic, governor), `wsm_host_governor_tests` (real: a busy process inside an outer
job is capped live to a quarter core, measured 0.21 to 0.24 cores against 0.95 uncapped, then released and measured 0.8+ again).
Not tested live: against the real QEMU, which this work may not start.
