# Undoes deploy.ps1: the Mac goes back to the previous QEMU, reims-ctl, vm.toml (NVIDIA) and OpenCore image.
#   .\rollback.ps1 -DryRun    prints the steps only.
# Needs the *.pre-gpuswap backups deploy.ps1 made. The Mac is stopped and started again.
param([switch]$DryRun)
$ErrorActionPreference = 'Stop'
# wsmd wants its access token on every request; it writes a new one each time it starts (docs/architecture.md).
function Wsm-Auth { $t = "$env:LOCALAPPDATA\WSM\api-token"; if (Test-Path $t) { @{ Authorization = 'Bearer ' + (Get-Content -Raw $t).Trim() } } else { @{} } }
$W = "$env:LOCALAPPDATA\Programs\WSM"
$R = "$W\runtime\reims-ctl"; $Q = "$R\qemu"; $V = "$R\vms\wsm-default"
$CtlBin = "$W\cache\cargo\bin"; $Cfg = "$W\runtime\config\reims-ctl"
$Api = 'http://127.0.0.1:17421'
function Do-It([string]$what, [scriptblock]$sb) { if ($DryRun) { Write-Host "  [dry-run] $what" -ForegroundColor Yellow } else { Write-Host "  $what"; & $sb } }
if (-not (Test-Path "$Q\current.pre-gpuswap") -and -not $DryRun) { throw "no backup: $Q\current.pre-gpuswap (nothing to roll back)" }
if (-not (Test-Path "$V\vm.toml.pre-gpuswap") -and -not $DryRun) { throw "no backup: $V\vm.toml.pre-gpuswap" }
if (-not (Test-Path "$V\opencore.qcow2.pre-gpuswap") -and -not $DryRun) { throw "no backup: $V\opencore.qcow2.pre-gpuswap" }

Write-Host '[1] stop the Mac' -ForegroundColor Cyan
Do-It 'POST /api/vm/stop, wait for QEMU to exit (forced stop if needed)' {
    try { Invoke-RestMethod -Headers (Wsm-Auth) -Method Post "$Api/api/vm/stop" -TimeoutSec 300 | Out-Null } catch { Write-Host "  stop: $($_.Exception.Message)" }
    for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
    Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force
}

Write-Host '[2] restore the files' -ForegroundColor Cyan
Do-It 'qemu\current -> qemu\current.amd-failed (kept), qemu\current.pre-gpuswap -> qemu\current' {
    if (Test-Path "$Q\current.amd-failed") { Remove-Item "$Q\current.amd-failed" -Recurse -Force }
    if (Test-Path "$Q\current") { Rename-Item "$Q\current" 'current.amd-failed' }
    Rename-Item "$Q\current.pre-gpuswap" 'current'
}
Do-It 'vm.toml, opencore.qcow2, OVMF_VARS.fd back from *.pre-gpuswap (the AMD versions are kept as *.amd)' {
    foreach ($f in 'vm.toml', 'opencore.qcow2', 'OVMF_VARS.fd') {
        if (Test-Path "$V\$f.pre-gpuswap") { if (Test-Path "$V\$f") { Copy-Item "$V\$f" "$V\$f.amd" -Force }; Copy-Item "$V\$f.pre-gpuswap" "$V\$f" -Force }
    }
}
Do-It 'reims-ctl.exe, reims-util.exe and config\reims-ctl back' {
    foreach ($f in 'reims-ctl.exe', 'reims-util.exe') { if (Test-Path "$CtlBin\$f.pre-gpuswap") { Copy-Item "$CtlBin\$f.pre-gpuswap" "$CtlBin\$f" -Force } }
    if (Test-Path "$Cfg.pre-gpuswap") { Remove-Item $Cfg -Recurse -Force -ErrorAction SilentlyContinue; Copy-Item "$Cfg.pre-gpuswap" $Cfg -Recurse }
}

Write-Host '[3] start the Mac and check' -ForegroundColor Cyan
Do-It 'POST /api/vm/start, wait for ssh' {
    Invoke-RestMethod -Headers (Wsm-Auth) -Method Post "$Api/api/vm/start" -TimeoutSec 300 | Out-Null
    $ok = $false
    for ($i = 0; $i -lt 180; $i++) { ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo up' 2>$null | Out-Null; if ($LASTEXITCODE -eq 0) { $ok = $true; break }; Start-Sleep 5 }
    if (-not $ok) { throw 'the Mac did not answer ssh in 15 minutes after the rollback' }
    ssh wsm 'system_profiler SPDisplaysDataType | grep Chipset; df -h | grep -c "/Volumes/Windows"'
}
Write-Host 'Rolled back. The *.pre-gpuswap backups are still there; remove them by hand when you are sure.' -ForegroundColor Green
