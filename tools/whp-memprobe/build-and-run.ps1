# Builds whp_memprobe.c with Visual Studio's cl in %TEMP%\memprobe and runs it (tools/whp-memprobe/README.md).
# Nothing is installed or changed on the PC. Run from any PowerShell; as administrator it also reads the page lists.
#   powershell -ExecutionPolicy Bypass -File tools\whp-memprobe\build-and-run.ps1 [-MiB 2048] [-Section] [-Settle 1500]
param([int]$MiB = 1024, [switch]$Section, [switch]$Private, [int]$Settle = 1500)
$ErrorActionPreference = 'Stop'
$out = Join-Path $env:TEMP 'memprobe'
New-Item -ItemType Directory -Force -Path $out | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'whp_memprobe.c') $out -Force

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw 'Visual Studio (or its Build Tools) with the C++ workload is needed for cl.exe' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'no Visual Studio with the x64 C++ tools found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

Push-Location $out
try {
    cmd /c "`"$vcvars`" >nul && cl /nologo /O2 /W3 whp_memprobe.c psapi.lib advapi32.lib"
    if ($LASTEXITCODE -ne 0) { throw "cl failed ($LASTEXITCODE)" }
    $probeArgs = @("$MiB", '--settle', "$Settle")
    if ($Section) { $probeArgs += '--section' }
    if ($Private) { $probeArgs += '--private' }
    & .\whp_memprobe.exe @probeArgs | Tee-Object -FilePath (Join-Path $out 'result.txt')
    Write-Host "`nSaved to $out\result.txt (send back the RESULT line)."
} finally {
    Pop-Location
}
