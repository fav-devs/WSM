# Third-party notices

The Apache-2.0 license at the repository root covers original WSM code and
documentation, not third-party works. Keep upstream notices and license terms
with copies or modifications of those works. Do not remove an upstream notice
or replace it with WSM's copyright. Community media and third-party artwork
are excluded from the default source-code license unless separately stated.

## Main components

| Component | Source / reference | License and notices |
| --- | --- | --- |
| reims-vgpu, including reims-ctl/reims-util | [steelbrain/reims-vgpu](https://github.com/steelbrain/reims-vgpu), 0.2.8 baseline `26fbaaa67` | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/reims-vgpu-NOTICE.txt). QEMU and dependencies have separate terms. |
| metal2vulkan | [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan), 0.2.8 baseline `2b45a18b5` | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/metal2vulkan-NOTICE.txt). |
| QEMU / QEMU integration | [steelbrain/qemu-reims-vgpu](https://github.com/steelbrain/qemu-reims-vgpu); baseline and compatibility patch references in [QEMU-SOURCES.txt](packaging/patches/QEMU-SOURCES.txt) | [QEMU LICENSE](LICENSES/third-party/QEMU-LICENSE.txt) and [COPYING](LICENSES/third-party/QEMU-COPYING.txt). Individual files, firmware and libraries may have additional terms. |
| maclator | [linuxkid473/maclator](https://github.com/linuxkid473/maclator), local reference `2d2f5b3ea1a327b9c90872ddac7be7c6011e1ee8` | MIT; copyright Vihaan Nathan. [License](LICENSES/third-party/maclator-LICENSE.txt). |
| rebar | [OverlordDev/rebar](https://github.com/OverlordDev/rebar), local reference `4b233da0410c73cf2eb7539df545a3d5b33a74c7` | MIT; copyright OverlordDev. [License](LICENSES/third-party/rebar-LICENSE.txt). |
| .NET runtime (bundled with the Manager) | [dotnet/runtime](https://github.com/dotnet/runtime); the Manager in `bin\winui` is a self-contained .NET 9 publish | MIT; copyright .NET Foundation and Contributors. [License](LICENSES/third-party/dotnet-LICENSE.txt); the runtime's own third-party notices ship as `licenses/dotnet-ThirdPartyNotices.txt` (copied from the .NET SDK by `packaging/copy-licenses.ps1`). |
| Windows App SDK / WinUI 3 runtime (bundled with the Manager) | [Microsoft.WindowsAppSDK](https://www.nuget.org/packages/Microsoft.WindowsAppSDK) `1.7.250606001`, self-contained in `bin\winui` | Microsoft Software License Terms: [license](LICENSES/third-party/WindowsAppSDK-LICENSE.txt) and [notice](LICENSES/third-party/WindowsAppSDK-NOTICE.txt). |
| Windows Community Toolkit (SettingsControls) | [CommunityToolkit.WinUI.Controls.SettingsControls](https://www.nuget.org/packages/CommunityToolkit.WinUI.Controls.SettingsControls) `8.2.250402` and its CommunityToolkit dependencies | MIT; copyright .NET Foundation and Contributors. [License](LICENSES/third-party/CommunityToolkit-LICENSE.txt). |
| Microsoft WebView2 SDK (loader and WinRT projection only) | [Microsoft.Web.WebView2](https://www.nuget.org/packages/Microsoft.Web.WebView2) `1.0.2903.40`, a dependency of the Windows App SDK package; its `WebView2Loader.dll` / `Microsoft.Web.WebView2.Core.dll` can land in `bin\winui` | [Microsoft license](LICENSES/third-party/WebView2-LICENSE.txt) and [notice](LICENSES/third-party/WebView2-NOTICE.txt). WSM itself no longer uses WebView2 and doesn't need the WebView2 Runtime. |
| Microsoft.Windows.SDK.BuildTools | [NuGet](https://www.nuget.org/packages/Microsoft.Windows.SDK.BuildTools) `10.0.26100.4188` | Build-time only (the Manager's build); not redistributed. |
| EDK2 firmware | [tianocore/edk2](https://github.com/tianocore/edk2) | Multiple upstream notices; packaged firmware notices are supplied as `licenses/edk2-licenses.txt`. |
| OpenCore | [acidanthera/OpenCorePkg](https://github.com/acidanthera/OpenCorePkg), acquired by runtime setup | Retains its upstream license and notices. It is not relicensed as WSM code. |
| Liberator, downloaded on demand for the experimental macOS 27 build | [nullmoth/liberator](https://github.com/nullmoth/liberator); pinned release and SHA-256 values in [wsm27-build.sh](src/wsm-guest/macos27/wsm27-build.sh) | PolyForm Noncommercial 1.0.0; copyright and terms remain with nullmoth/upstream. Downloaded separately from its official release, not relicensed under WSM's Apache-2.0 license. |

The reference revisions identify the inspected local upstream checkouts, not
a claim that every earlier or later WSM installer contains exactly those builds.
Release maintainers must record the actual upstream revisions and patches used.
Transitive Rust crates, QEMU DLLs and firmware retain their individual licenses;
this table is not an exhaustive software bill of materials.

## WSM code that runs inside other programs

These parts are WSM's own work but are built into, or loaded by, third-party
programs. Their license situation is listed here so it is not lost.

| Part | Where | Notes |
| --- | --- | --- |
| QEMU device sources: `wsm-fs-pci`, `virtio-fs-wsm-pci`, `wsm-probe-pci`, `wsm-bus-pci`, `wsm-uvc` | `packaging/qemu/` | Compiled into QEMU. A QEMU binary that contains them is distributed under QEMU's terms ([LICENSE](LICENSES/third-party/QEMU-LICENSE.txt), [COPYING](LICENSES/third-party/QEMU-COPYING.txt)). `virtio-fs-wsm-pci.c` and `wsm-probe-pci.c` state "GPLv2-or-later like QEMU"; the others carry no license statement yet and must be given a GPL-2.0-compatible one before a QEMU binary containing them is distributed. |
| QEMU WHPX patch | `packaging/qemu/whpx-wsm.patch` | A modification of QEMU (`target/i386/whpx`); it is covered by QEMU's GPL terms and must be published with any QEMU binary built from it. |
| macOS kernel extensions: WsmFs / WsmFsClient, WsmBus, WsmProbe | `src/wsm-fs-kext`, `src/wsm-guest-agent/bus/kext`, `src/wsm-probe-kext` | WSM code (Apache-2.0 unless a file states otherwise), built on a Mac against Apple's macOS SDK and loaded through OpenCore. Apple's SDK is not redistributed. |
| macOS user-space helpers and the WSM Audio HAL plug-in | `src/wsm-guest-agent`, `src/wsm-guest` | WSM code (Apache-2.0 unless stated otherwise), built against Apple's SDKs on a Mac. |
| Windows file-system host (`wsmfuse.dll`, `wsm-virtiofsd`) | `src/wsm-virtiofs`, `src/wsm-storage` | WSM code (Apache-2.0 unless stated otherwise). |

## Used but not bundled

WSM uses these programs when they are present. It does not ship them; each is
installed separately under its own license.

| Component | Used for | Reference |
| --- | --- | --- |
| Npcap | Bridged networking: `wsm-netbridge.exe` loads `wpcap.dll` from an Npcap install | [npcap.com](https://npcap.com/) (Npcap license) |
| UsbDk | Giving a USB device to the Mac (`wsm usb`) | [daynix/UsbDk](https://github.com/daynix/UsbDk) (Apache-2.0) |
| Windows OpenSSH client | SSH to the guest | Part of Windows |
| Homebrew, `mas` | App installs and updates inside the Mac, when configured | [Homebrew](https://brew.sh/) (BSD-2-Clause), [mas-cli/mas](https://github.com/mas-cli/mas) (MIT) |
| Sparkle appcasts | Reading an app's update feed (WSM parses the feed; it does not ship Sparkle) | [sparkle-project/Sparkle](https://github.com/sparkle-project/Sparkle) |
| Node.js | `tools/mock-wsmd` and the brand tooling, development only | [nodejs.org](https://nodejs.org/) |

## Documentation assets

`docs/media/social-preview.png` sets text in the Inter typeface
([rsms/inter](https://github.com/rsms/inter), SIL Open Font License 1.1). The
font itself is not redistributed.

## Redistributing a build

- Include WSM's `LICENSE`, `NOTICE`, this document and the applicable upstream
  notices and complete license texts. The packager must fail if its required
  notice bundle is missing, instead of silently omitting it.
- For GPL/LGPL components, satisfy their applicable corresponding-source and
  modification/relinking requirements. A link to an unrelated latest checkout
  is not a substitute for the sources and patches corresponding to a binary.
- Keep the QEMU source/patch references with the release. Check obligations for
  all additional dependencies and any newly bundled binaries before shipping.
- New contributions containing borrowed code must identify the original source,
  version/commit, license, copyright holder and modifications in the PR.

Full GPL-2.0, GPL-3.0 and LGPL-3.0 texts are in `LICENSES/third-party/`.
macOS itself is downloaded separately by setup; WSM's code license grants no
rights to Apple's operating system or other proprietary applications.
