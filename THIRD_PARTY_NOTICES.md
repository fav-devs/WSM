# Third-party notices

The Apache-2.0 license at the repository root covers original WSM code and
documentation, not third-party works. Keep upstream notices and license terms
with copies or modifications of those works. Do not remove an upstream notice
or replace it with WSM's copyright. Community media and third-party artwork
are excluded from the default source-code license unless separately stated.

## Main components

| Component | Source / reference | License and notices |
| --- | --- | --- |
| reims-vgpu, including reims-ctl/reims-util | [steelbrain/reims-vgpu](https://github.com/steelbrain/reims-vgpu), local reference `3731afd9b13416a24f74ec27a90b3913aef2dcc0` | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/reims-vgpu-NOTICE.txt). QEMU and dependencies have separate terms. |
| metal2vulkan | [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan), local reference `89fb4207967f7a354d3ae96b9d5f09d3ba852ad4` | `GPL-2.0-or-later OR LGPL-3.0-or-later`; [upstream notice](LICENSES/third-party/metal2vulkan-NOTICE.txt). |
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

The reference revisions identify the inspected local upstream checkouts, not
a claim that every earlier or later WSM installer contains exactly those builds.
Release maintainers must record the actual upstream revisions and patches used.
Transitive Rust crates, QEMU DLLs and firmware retain their individual licenses;
this table is not an exhaustive software bill of materials.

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
