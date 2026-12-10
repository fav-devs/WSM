# FAQ

## About WSM

**What is WSM?**
Windows Subsystem for macOS. It runs macOS in a virtual machine that you never have to look at, and shows each Mac
app as a normal Windows window. When you want the whole Mac, you can open it in one window, full screen, or as a
separate signed-in session.

**Is it a virtual machine?**
Yes, underneath: QEMU with Windows' hypervisor (WHPX) and a virtual GPU (reims-vgpu). WSM's work is everything
around it: windows, files, links, notifications, devices, setup and configuration.

**Is it finished?**
No. The core from the 0.2.6 release is in daily use. Much of the newer work is written and unit-tested but not
yet run end to end on a Windows PC with a Mac guest. The [status table](../README.md#status) is kept honest.

**How does it relate to mxhm11cr/WSM and Reims-Go?**
This project started from [mxhm11cr/WSM](https://github.com/mxhm11cr/WSM) at its 0.2.6 release and has grown since
([changelog.md](changelog.md)). [Reims-Go](https://github.com/Nwflower/Reims-Go) is an independent frontend for
the same runtime, focused on a full macOS desktop in a VM window. All three rely on the reims-vgpu, metal2vulkan,
QEMU, OpenCore and EDK2 projects.

## Licensing and legal

**Does WSM include macOS?**
No. Setup downloads macOS from Apple's servers onto your PC and shows Apple's software license, which you must
accept before macOS is installed.

**Am I allowed to run macOS this way?**
Apple's macOS license allows macOS to run only on Apple-branded hardware. Running it on other hardware is outside
those terms. WSM does not change that, and it does not give legal advice: whether and how you use macOS is your
responsibility. Read the license during setup.

**What license is WSM under?**
WSM's own code and documentation: [Apache-2.0](../LICENSE). Bundled components keep their own licenses
([THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)). WSM is not affiliated with Apple or Microsoft.

## Accounts and privacy

**Does WSM use my Apple Account?**
No. Setup clicks past the Apple Account screen and never enters or submits Apple ID credentials. If you want the
App Store or iCloud, sign in yourself inside the Mac. WSM does not automate that.

**What data leaves my PC?**
Nothing about you. WSM has no telemetry, analytics, crash upload or account. Its own network traffic is:

- the macOS download from Apple during setup;
- a daily check for a newer WSM release on GitHub (it reads the public release list);
- app downloads and updates from the sources you set up (Homebrew, the App Store, Sparkle feeds, download URLs).

Mac apps you run reach the internet like they would on a Mac. Diagnostic reports are saved on your PC and only
leave it if you attach them to an issue yourself.

**Can other devices or web pages reach the Mac?**
Not by default. WSM listens only on `127.0.0.1`, refuses requests from web pages, and the Mac sits behind NAT. You
can open it with port forwards or bridged networking. See [architecture.md](architecture.md#security-model).

## Performance and hardware

**How fast is it?**
On an x64 PC with hardware acceleration and an NVIDIA GPU, app windows stream at about 60 fps, with about 30 ms
from key press to picture in development measurements ([PERFORMANCE.md](PERFORMANCE.md)). Heavy CPU and GPU work
is slower than on a real Mac. On Windows on ARM64, macOS runs in software emulation and is several times slower.

**How much memory should I give the Mac?**
About 4 GB for ordinary apps and Xcode without the Simulator, 8 GB or more with 6 or more cores for the iOS
Simulator (on a PC with 16 GB). Leave enough for Windows. Resource profiles can start the Mac lean for app windows
and larger for the desktop ([resource-profiles.md](resource-profiles.md)).

**Does the Mac keep all that memory while it runs?**
Without help, yes: QEMU on Windows holds the full size from the start. *Adaptive memory* (experimental) changes that:
a balloon in WSM's own kext hands memory macOS is not using back to Windows and returns it the moment macOS needs it,
keeping 1 GB of headroom by default. It is merged but has not yet run on a real PC
([adaptive-memory.md](adaptive-memory.md)).

**Why doesn't my AMD graphics card work yet?**
With the GPU runtime WSM ships today, macOS boots on a Radeon but the GPU faults on the first draw
(`ERROR_DEVICE_LOST`). This is a known upstream bug in the virtual GPU's Metal-to-Vulkan layer, fixed there in early
December 2026. The newer upstream runtime was verified here: macOS ran on an RX 5700 with no faults. WSM's QEMU
patches are already rebased onto it (branch `feature/amd-gpu`); it ships once NVIDIA is re-tested on the same build.
Until then, keep the Mac on an NVIDIA GPU, or Auto. Details: [amd-gpu.md](amd-gpu.md).

**Does it work with an Intel or AMD CPU?**
Both, with virtualization turned on in the firmware (VT-x or AMD-V/SVM). The GPU is the limit, not the CPU.

**Can I use Windows on ARM?**
It installs and runs, but macOS is emulated in software (TCG) and is several times slower.

## Using it

**Will every Mac app work?**
No. The Mac is an Intel (x86-64) Mac, so apps built only for Apple silicon do not run, and features that need
Apple hardware (AirDrop, Continuity) are not available. Many apps work well, including Xcode, the iOS Simulator, Safari and GarageBand. Results
vary by app.

**Can I reach my Windows files from the Mac, and the other way round?**
Yes. Windows drives are under `~/Windows` in the Mac, and the Mac home folder shows in Explorer as **WSM Mac**. An
optional native shared folder is much faster for development work ([native-storage.md](native-storage.md)).

**Why is the first app slow to open?**
After a full shutdown, macOS has to boot first. When it is only paused, apps open in seconds. Use an SSD.

**Can I script my setup?**
Yes. `wsm.toml` describes it, and `wsm config apply` applies it ([wsmfile.md](wsmfile.md)). The `wsm` command line
covers the rest ([mac-shell.md](mac-shell.md)).

**Can AI agents use the Mac?**
Through `wsm mcp`, behind switches you control, with every call logged ([agents.md](agents.md)).

**How do I back up the Mac?**
Restore points inside the disk, or an exported backup on a USB drive or NAS ([snapshots.md](snapshots.md)).

More: [troubleshooting.md](troubleshooting.md), [getting-started.md](getting-started.md).
