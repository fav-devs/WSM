# Builds the WSM Manager (WinUI 3, src\wsm-manager-winui) and publishes it to <BinDir>\winui, next to WsmManager.exe.
#
#   pwsh scripts\build-manager-winui.ps1                  # build + publish to build\native\bin\winui
#   pwsh scripts\build-manager-winui.ps1 -BuildOnly       # dotnet build -c Release -p:Platform=x64 only
#
# Needs the .NET 9 SDK (x64). The publish is self-contained and untrimmed (the .NET runtime and the Windows App SDK
# runtime are in the folder), so the target PC needs nothing installed. "cmake --build build\native" does the same
# (WSM_BUILD_WINUI_MANAGER, on by default) and packaging\build-release.ps1 calls this script when bin\winui is empty.
# WsmManager.exe starts the app; the password calls need wsm_manager_bridge.dll from the C++ build
# (cmake --build build\native --target wsm_manager_bridge) in <BinDir>.
param([string]$BinDir = "", [string]$Configuration = "Release", [switch]$BuildOnly)

$ErrorActionPreference = 'Stop'
$root    = Split-Path -Parent $PSScriptRoot
$project = Join-Path $root 'src\wsm-manager-winui\WsmManager.csproj'
if (-not $BinDir) { $BinDir = Join-Path $root 'build\native\bin' }

$dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
if (-not $dotnet) { throw 'dotnet not found. Install the .NET 9 SDK (x64): https://dotnet.microsoft.com/download/dotnet/9.0' }
$sdks = & dotnet --list-sdks
if (-not ($sdks | Where-Object { $_ -match '^(9|[1-9][0-9])\.' })) { throw "No .NET 9 or newer SDK found. Installed: $($sdks -join ', ')" }
if (-not ($sdks | Where-Object { $_ -match '^9\.' })) { Write-Warning 'No .NET 9 SDK found; building with a newer SDK (the app targets net9.0).' }

& dotnet build $project -c $Configuration -p:Platform=x64
if ($LASTEXITCODE -ne 0) { throw "dotnet build failed ($LASTEXITCODE)" }
if ($BuildOnly) { return }

$out = Join-Path $BinDir 'winui'
& dotnet publish $project -c $Configuration -p:Platform=x64 -r win-x64 --self-contained true -o $out
if ($LASTEXITCODE -ne 0) { throw "dotnet publish failed ($LASTEXITCODE)" }
if (-not (Test-Path (Join-Path $BinDir 'wsm_manager_bridge.dll'))) {
    Write-Warning "wsm_manager_bridge.dll isn't in $BinDir yet: the runtime and full-session passwords stay hidden until it is built."
}
Write-Host "WinUI Manager published to $out"
Write-Host "Start it with: $(Join-Path $BinDir 'WsmManager.exe')"
