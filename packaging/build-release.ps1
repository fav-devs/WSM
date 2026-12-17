# WSM release packager.
#
# Builds dist\WSM-<ver>-win64\ (and a .zip of it): everything a clean Windows PC needs to set up
# the macOS runtime and run Mac apps, and nothing from this machine (no runtime disk, no apps
# list, no browser cache, no keys). macOS itself is never shipped: setup downloads it from Apple
# on the user's PC.
#
# Layout (paths the code resolves relative to the install root):
#   bin\                      wsm.exe, wsmd.exe, WsmManager.exe, wsmlaunch.exe, wsm_manager_bridge.dll
#   bin\winui\                the Manager (WinUI 3), self-contained: .NET and the Windows App SDK runtime included
#   src\wsm-guest\...         scripts WSM copies into macOS (install, trim, shrink, first boot)
#   guest\                    the guest payload: wsm-guest.json + wsm-guest-<ver>.zip (docs/guest-bundle.md),
#                             installed into macOS by wsmd after each connect when it differs
#   cache\cargo\bin\          reims-ctl.exe + reims-util.exe (runtime owner, OpenCore builder)
#   runtime\reims-ctl\qemu\current\   QEMU with reims-vgpu, x86-64 only, debug info stripped
#   runtime\reims-ctl\prebuilt\       the GPU option ROM and macOS GPU kexts
#   licenses\
#
# -BuildManager publishes the WinUI Manager to <BinDir>\winui first (scripts\build-manager-winui.ps1). Without it,
# the Manager is published only when <BinDir>\winui doesn't have it yet (a CMake build already publishes it there).
param([string]$Version = "0.2.0", [switch]$NoZip, [string]$BinDir = "", [string]$QemuDir = "", [switch]$BuildManager,
      [string]$GuestPrebuilt = "")   # helpers built on a Mac (build-guest-bundle.py --prebuilt)

$ErrorActionPreference = 'Stop'
$root  = Split-Path -Parent $PSScriptRoot
if ($Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._-]*$') { throw 'Invalid package version' }
$stage = Join-Path $root "dist\WSM-$Version-win64"
$zip   = Join-Path $root "dist\WSM-$Version-win64.zip"
$strip = Join-Path $root "toolchains\msys64\clang64\bin\llvm-strip.exe"
if (-not $BinDir) { $BinDir = Join-Path $root 'build\native\bin' }

function Copy-Dir($from, $to, [string[]]$excludeFiles = @(), [string[]]$excludeDirs = @()) {
    New-Item -ItemType Directory -Force -Path $to | Out-Null
    $args = @($from, $to, '/E', '/NFL', '/NDL', '/NJH', '/NJS', '/NP', '/R:1', '/W:1')
    if ($excludeFiles.Count) { $args += '/XF'; $args += $excludeFiles }
    if ($excludeDirs.Count)  { $args += '/XD'; $args += $excludeDirs }
    & robocopy @args | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "copy failed: $from -> $to (robocopy $LASTEXITCODE)" }
}

# Fresh stage every time: an old stage once picked up a browser cache (the old web Manager's WebView2 profile).
$distRoot = [IO.Path]::GetFullPath((Join-Path $root 'dist')) + [IO.Path]::DirectorySeparatorChar
if (-not [IO.Path]::GetFullPath($stage).StartsWith($distRoot, [StringComparison]::OrdinalIgnoreCase)) { throw 'Stage must remain inside dist' }
if (Test-Path $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path "$stage\bin", "$stage\licenses" | Out-Null

# 1. WSM itself.
foreach ($exe in 'wsm.exe', 'wsmd.exe', 'WsmManager.exe', 'wsmlaunch.exe', 'wsm-netbridge.exe') {
    $p = Join-Path $BinDir $exe
    if (-not (Test-Path $p)) { throw "missing $exe - build first (cmake --build build\native)" }
    Copy-Item $p "$stage\bin\" -Force
}
# The virtio-fs device process for the native shared folder (docs/native-storage.md), when the build has it.
$vfs = Join-Path $BinDir 'wsm-virtiofsd.exe'
if (Test-Path $vfs) { Copy-Item $vfs "$stage\bin\" -Force }
# The Manager: WsmManager.exe starts bin\winui\WsmManagerWinUI.exe, which needs wsm_manager_bridge.dll for the passwords.
# Built by "cmake --build build\native" (WSM_BUILD_WINUI_MANAGER is on by default) or scripts\build-manager-winui.ps1.
# hostfxr/coreclr and Microsoft.WindowsAppRuntime.dll prove the publish is self-contained (no runtime to install).
$bridge = Join-Path $BinDir 'wsm_manager_bridge.dll'
if (-not (Test-Path $bridge)) { throw 'missing wsm_manager_bridge.dll - build first (cmake --build build\native)' }
Copy-Item $bridge "$stage\bin\" -Force
$winui = Join-Path $BinDir 'winui'
if ($BuildManager -or -not (Test-Path (Join-Path $winui 'WsmManagerWinUI.exe'))) {
    & (Join-Path $root 'scripts\build-manager-winui.ps1') -BinDir $BinDir
}
foreach ($f in 'WsmManagerWinUI.exe', 'WsmManagerWinUI.dll', 'hostfxr.dll', 'coreclr.dll', 'Microsoft.WindowsAppRuntime.dll',
               'Microsoft.WinUI.dll', 'CommunityToolkit.WinUI.Controls.SettingsControls.dll', 'Assets\wsm.ico', 'Assets\wsm.png') {
    if (-not (Test-Path (Join-Path $winui $f))) {
        throw "missing winui\$f - build the Manager first (pwsh scripts\build-manager-winui.ps1 or cmake --build build\native)"
    }
}
Copy-Dir $winui "$stage\bin\winui"
foreach ($d in 'agent', 'provision') {
    Copy-Dir (Join-Path $root "src\wsm-guest\$d") "$stage\src\wsm-guest\$d"
}
# The guest payload (docs/guest-bundle.md). Without it WSM still works; the Mac keeps what it has and
# GET /api/guest/status reports "bundle": null.
$py = Get-Command python3, python, py -ErrorAction SilentlyContinue | Where-Object { $_.Source -notlike "*WindowsApps*" } | Select-Object -First 1
if ($py) {
    $gargs = @((Join-Path $root 'scripts\build-guest-bundle.py'), '--out', "$stage\guest")
    if ($GuestPrebuilt) { $gargs += @('--prebuilt', $GuestPrebuilt) }
    & $py.Source @gargs
    if ($LASTEXITCODE -ne 0) { throw "build-guest-bundle.py failed ($LASTEXITCODE)" }
} else { Write-Warning "python not found: no guest payload in this release (no guest\ folder)" }

# 2. The runtime owner.
New-Item -ItemType Directory -Force -Path "$stage\cache\cargo\bin" | Out-Null
foreach ($exe in 'reims-ctl.exe', 'reims-util.exe') { Copy-Item (Join-Path $root "cache\cargo\bin\$exe") "$stage\cache\cargo\bin\" -Force }
Copy-Dir (Join-Path $root 'runtime\reims-ctl\prebuilt') "$stage\runtime\reims-ctl\prebuilt"

# 3. QEMU, as a real folder (reims-ctl loads qemu\current\bin\qemu-system-x86_64.exe).
#    Only what an x86-64 macOS guest uses: no firmware for other CPUs, no second (windowless)
#    QEMU build, no developer tools.
if (-not $QemuDir) { $QemuDir = Join-Path $root 'runtime\reims-ctl\qemu\current' }
$qemu = (Get-Item -LiteralPath $QemuDir).FullName
$t = (Get-Item $qemu).Target; if ($t) { $qemu = @($t)[0] }
$otherCpus = @('edk2-aarch64-*', 'edk2-riscv64-*', 'edk2-loongarch64-*', 'hexagon*', 'hppa-firmware*', 'openbios-*',
               's390-ccw.img', 'slof.bin', 'skiboot.lid', 'u-boot*', 'palcode-clipper', 'opensbi-*', 'npcm*',
               'ast27x0_bootrom.bin', 'QEMU,*.bin', 'vof*.bin', 'pnv-pnor.bin', 'qemu_vga.ndrv', 'dtb')
$devTools  = @('qemu-system-x86_64w.exe', 'qemu-io.exe', 'qemu-nbd.exe', 'qemu-storage-daemon.exe', 'qemu-edid.exe',
               'elf2dmp.exe', '*.exe.debug-orig', '*.pdb', '*.log', '*.jsonl')
Copy-Dir $qemu "$stage\runtime\reims-ctl\qemu\current" ($otherCpus + $devTools) @('include')
# These two files are required by the bundled x86-64 QEMU command line. A package
# without them starts reims-ctl but fails before the guest is created (issue #38).
foreach ($asset in 'share\kvmvapic.bin', 'share\efi-virtio.rom') {
    $p = Join-Path "$stage\runtime\reims-ctl\qemu\current" $asset
    if (-not (Test-Path $p -PathType Leaf)) { throw "missing required QEMU runtime asset in package: $asset" }
}
# The QEMU build must carry WSM's WHPX fixes (nested-virtualization fallback, startup IPIs for
# the extra vCPUs). 0.2.5 was packaged from an older build without them and failed with
# "WHPX: Failed to create a virtual processor" on some PCs (issue #138).
$qexe = [System.IO.File]::ReadAllBytes("$stage\runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe")
$qtext = [System.Text.Encoding]::ASCII.GetString($qexe)
# The nested-virtualization fallback is worded one of three ways, by the QEMU tree it came from (QEMU c143c2f437
# and later, the 0.2.8 GPU stack, has it itself: "Failed to enable nested virtualization,").
foreach ($markers in @('whpx_forward_startup_ipis'), @('continuing without nested virt', 'going on without it', 'Failed to enable nested virtualization,')) {
    if (-not ($markers | Where-Object { $qtext.Contains($_) })) { throw "bundled QEMU lacks the WHPX fix '$($markers[0])': build from the fixed QEMU (-QemuDir)" }
}
if (Test-Path $strip) {
    Get-ChildItem "$stage\runtime\reims-ctl\qemu\current\bin\*.exe" | ForEach-Object { & $strip --strip-debug $_.FullName }
} else { Write-Warning "llvm-strip not found: QEMU ships with debug info (~170 MB more)" }

# 4. Licences (QEMU is GPL-2.0: its source is the reims-vgpu checkout's QEMU tree).
& (Join-Path $PSScriptRoot 'copy-licenses.ps1') -Root $root -Stage $stage -QemuDir $qemu
foreach ($l in @(@('upstream\reims-vgpu\LICENSE', 'LICENSE-reims-vgpu.txt'), @('upstream\metal2vulkan\LICENSE', 'LICENSE-metal2vulkan.txt'),
                 @('upstream\maclator\LICENSE', 'LICENSE-maclator.txt'), @('upstream\rebar\LICENSE', 'LICENSE-rebar.txt'))) {
    $p = Join-Path $root $l[0]; if (Test-Path $p) { Copy-Item $p (Join-Path "$stage\licenses" $l[1]) }
}
foreach ($l in Get-ChildItem $qemu -File -Filter 'COPYING*' -ErrorAction SilentlyContinue) { Copy-Item $l.FullName "$stage\licenses\QEMU-$($l.Name).txt" }
foreach ($l in @('edk2-licenses.txt')) { $p = Join-Path $qemu "share\$l"; if (Test-Path $p) { Copy-Item $p "$stage\licenses\$l" } }
if ($QemuDir -and (Test-Path (Join-Path $PSScriptRoot 'patches\QEMU-SOURCES.txt'))) {
    Copy-Dir (Join-Path $PSScriptRoot 'patches') "$stage\licenses\qemu-patches"
}

# 5. Nothing personal may be in the package.
$leaks = Get-ChildItem $stage -Recurse -Force | Where-Object {
    $_.FullName -match '\\(webview2|EBWebView|vms|installers|base|snapshots)(\\|$)' -or
    $_.Name -in @('apps.json', 'id_ed25519', 'id_ed25519.pub', 'password', 'runtime-ready.json', 'license-acceptance.json', 'recent-apps.txt') -or
    $_.Extension -in @('.qcow2', '.img', '.dmg')
}
if ($leaks) { $leaks | ForEach-Object { Write-Host "  leak: $($_.FullName)" }; throw "the package contains files from this machine" }

$size = (Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Staged {0} ({1:N0} MB)" -f $stage, ($size / 1MB))
if (-not $NoZip) {
    if (Test-Path $zip) { Remove-Item -Force $zip }
    & "$env:SystemRoot\System32\tar.exe" -a -cf $zip -C (Split-Path $stage) (Split-Path $stage -Leaf)
    if ($LASTEXITCODE -ne 0) { throw "zip failed" }
    Write-Host ("Packaged {0} ({1:N0} MB)" -f $zip, ((Get-Item $zip).Length / 1MB))
}
