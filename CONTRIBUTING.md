# Contributing to WSM

Thank you for helping improve WSM. It is still actively developed; preserving
working installations matters more than merging changes quickly.

## Before starting

Search existing issues and PRs. Discuss substantial architecture, setup, runtime,
dependency or user-experience changes in an issue first. Keep each PR focused,
explain the trigger and resulting behavior, and identify its related issue.
Use the issue forms for bugs and requests; report vulnerabilities through
[SECURITY.md](SECURITY.md), not a public issue.

## Building

You need a Windows x64 PC for the native build. Much of the logic also builds and
tests on Linux (see [Tests](#tests)).

**Tools:** Visual Studio 2022 (or Build Tools) with the C++ desktop workload,
CMake 3.25 or newer, the .NET 9 SDK (x64) for the Manager, and PowerShell 7.

```powershell
# Everything, including the WinUI Manager (published self-contained to bin\winui)
cmake -S . -B build\native -G "Visual Studio 17 2022" -A x64
cmake --build build\native --config Release --parallel

# C++ only, then the Manager separately (this is what CI does)
cmake -S . -B build\ci -G "Visual Studio 17 2022" -A x64 -DWSM_BUILD_WINUI_MANAGER=OFF
cmake --build build\ci --config Release --parallel
pwsh scripts\build-manager-winui.ps1 -BinDir build\ci\bin\Release
```

- `WSM_BUILD_WINUI_MANAGER` (default `ON`) builds and publishes the Manager from
  `src/wsm-manager-winui`. Neither the build nor WSM needs WebView2.
- `pwsh scripts\smoke-winui.ps1` checks that the Manager starts and that every page
  draws, against the running `wsmd` or `-Mock <scenario>` (`tools/mock-wsmd`, needs Node.js).
- **Release staging:** `pwsh packaging\build-release.ps1 -Version <ver> -BinDir <bin>`
  writes `dist\WSM-<ver>-win64\` and a zip. It needs the prepared runtime pieces
  (QEMU with reims-vgpu, `reims-ctl`, firmware). The installer is
  `ISCC /DStageDir="..." /DMyAppVersion="<ver>" packaging\wsm-setup.iss` (Inno Setup 6).
- **Guest pieces** (Objective-C helpers, kexts, the HAL plug-in) build on a Mac:
  `src/wsm-guest-agent/build-all.sh`, `src/wsm-fs-kext/build.sh`, and
  `scripts/build-guest-bundle.py` for the `wsmg` payload ([docs/guest-bundle.md](docs/guest-bundle.md)).
- **QEMU devices** (`packaging/qemu/`) are added to the reims-vgpu QEMU tree with
  their `add-to-tree.sh` scripts; see [docs/wsm-bus.md](docs/wsm-bus.md) and
  [docs/native-storage.md](docs/native-storage.md).

## Tests

| Where | Command | What runs |
|---|---|---|
| Windows | `ctest --test-dir build\native -C Release --output-on-failure` | The C++ test executables in `tests/CMakeLists.txt` (about 40). CI runs the headless subset listed in `.github/workflows/ci.yml`. |
| Linux, guest side | `sh tests/guest/run-all.sh` | Guest C cores, shell scripts (ShellCheck when installed; CI pins 0.11), plist and Objective-C syntax checks, mocked macOS tools. Needs a C compiler, SQLite headers and python3. CI runs this on Ubuntu. |
| Linux, host models | `sh tests/run-host-model-tests.sh` | Portable host logic (Mac apps, Companion, guest bundle, clipboard, drag, MCP, ...) with g++ and sanitizers. |
| Linux, bus and devices | `sh tests/bus/run.sh` | WSM bus rings, audio, camera, HID and USB logic ([docs/wsm-bus.md](docs/wsm-bus.md)). |
| Linux, Manager | `sh tests/manager-winui/check.sh` | Type-checks the WinUI Manager against the real WinUI assemblies and runs its unit tests (needs the .NET SDK). |

Guest tests never need macOS: they run the guest code against fake system trees and
mocked macOS tools. Things that only a real Mac or a real Windows PC can show are
listed in each feature page's "Not verified" section; say in your PR which of those
you ran.

## Branches

- `main` is the last release imported from upstream (0.2.6).
- `feature/all` is the integration branch. New work happens on `feature/<topic>`,
  branched from `feature/all`, and is merged back into it when its tests pass.
- Keep a feature branch up to date by merging `feature/all` into it, not by
  rebasing shared branches.
- Open pull requests against `feature/all` unless a maintainer asks otherwise.

## Real WSM testing is required for behavioral changes

Changes affecting installation, runtime behavior, app windows, input, storage,
updates or device integration must be tested in a real WSM environment before
merging. A successful build or automated test run alone is not sufficient.

Untested contributions are welcome as **draft PRs**. Clearly state what remains
untested. They require validation by the contributor, a maintainer or a trusted
tester before acceptance. Do not claim that code was tested because it compiles
or because an automated assistant says it should work.

Provide:

- The tested commit, WSM/Windows versions and relevant hardware/storage details.
- Exact reproduction and verification steps, expected/actual results and failures.
- Commands and results for relevant automated tests, plus manual WSM evidence.
- For setup changes: a fresh setup or the affected retry/resume path, as relevant.
- For updates/storage changes: an upgrade with existing runtime/apps preserved,
  and checks that another installation is not stopped, replaced or deleted.
- For window/input changes: the affected app, click/key/scroll/resize sequence,
  dialogs and relevant display scaling. Test the actual reported interaction.
- For devices: the real device/driver and attach/detach behavior, when applicable.

Use an isolated test installation and preserve working data. Never erase a user's
runtime to make a test pass. Attach relevant logs/screenshots or concise results,
reviewed for sensitive information. Setup reports benefit greatly from
`logs/provision.log` and the corresponding `.ppm` screen (ZIP it if necessary).
Runtime/app reports should include WSM's exported diagnostic report.

Documentation-only changes do not need a full macOS setup. Explain that scope
and validate links, examples and rendering. Maintainers decide the appropriate
validation for each change; do not mark irrelevant tests as passed.

## Review and merging

Keep the PR mergeable with the current `feature/all` (or the branch it targets). Resolve conflicts and rerun affected
tests after changes to the tested code. New commits can invalidate an earlier
approval or its testing evidence. Maintainers review compatibility, scope,
diagnostics and regression risk, and may request changes or further testing.
Submission does not guarantee acceptance, even when checks pass.

The `Windows build and headless tests` CI check builds the native targets and
runs selected tests that do not need a live macOS guest or desktop/GPU testing.
It is **not** proof that installation, rendering, input or a real device works.
Those workflows still need manual verification. There is no automatic merge
based solely on checked boxes or a green build.

## Licensing and attribution

Original WSM code is Apache-2.0 unless stated otherwise. Submit contributions
under the same terms for the original code you contribute; you retain your
copyright. Existing upstream code keeps its own license.

For borrowed or adapted code, identify its source URL, version/commit, license,
copyright holder and modifications. Preserve notices and update
`THIRD_PARTY_NOTICES.md` and the license bundle where needed. Do not add code
you lack permission to contribute, secrets, runtime disks, credentials, generated
caches, proprietary app installers or unrelated files.

Please communicate respectfully. One useful report with evidence is more helpful
than duplicates or repeated demands for an immediate merge or release.
