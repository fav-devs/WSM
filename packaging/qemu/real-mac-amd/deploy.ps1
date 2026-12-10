# Moves the REAL Mac to the newer reims-vgpu stack on the AMD Radeon RX 5700 (docs/amd-gpu.md).
#   .\deploy.ps1 -DryRun        prints every step, changes nothing (read-only checks only)
#   .\deploy.ps1                does it. Undo with rollback.ps1.
#
# What it changes (every file is backed up first, suffix .pre-gpuswap):
#   1. qemu\current            -> qemu\current.pre-gpuswap; the newer build (reims-vgpu e32ef4a, QEMU e887a6a, WSM's patches, wsm-fs-pci)
#                                 is installed as qemu\current, with wsmfuse.dll from the old one.
#   2. cache\cargo\bin\reims-ctl.exe + reims-util.exe -> newer builds (the older reims-ctl would hand the new QEMU the old graphics ROM/drivers).
#   3. config\reims-ctl (registry/migrations) -> config\reims-ctl.pre-gpuswap
#   4. vm.toml                 -> [extra_env] MESA_VK_DEVICE_SELECT=<Gpu> (the Mac renders on the AMD card)
#   5. opencore.qcow2          -> rebuilt by `reims-ctl update-opencore` on a COPY (new guest graphics drivers, same iMac20,1 identity),
#                                 then WsmFsClient.kext (the FIXED build) is injected from inside the Mac; one reboot.
#   Adaptive memory (wsm-bus-pci balloon) is NOT enabled: with balloon=discard the guest hangs ~90 s after the first shrink on this stack
#   (docs/amd-gpu.md); WsmBus.kext is only injected with -WithBus, and only meaningful with -BusDevice (balloon=off, counting only).
#
# The Mac is stopped (POST /api/vm/stop) and started again (POST /api/vm/start). Nothing else of WSM is replaced.
param(
    [switch]$DryRun,
    [string]$Gpu = '1002:731f',
    [string]$Qemu = 'C:\wsmq\data\reims-ctl\qemu\20261209-211602-e32ef4a27',
    [string]$CtlDir = 'C:\wsmq\keep\nightly\x\reims-vgpu-2026-12-09.e32ef4a-windows-x86_64\bin',
    [string]$Kexts = 'C:\wsmq\xfer',
    [switch]$WithBus,
    [int]$MinFreeGB = 6
)
$ErrorActionPreference = 'Stop'
# wsmd wants its access token on every request; it writes a new one each time it starts (docs/architecture.md).
function Wsm-Auth { $t = "$env:LOCALAPPDATA\WSM\api-token"; if (Test-Path $t) { @{ Authorization = 'Bearer ' + (Get-Content -Raw $t).Trim() } } else { @{} } }
$W = "$env:LOCALAPPDATA\Programs\WSM"
$R = "$W\runtime\reims-ctl"; $Q = "$R\qemu"; $V = "$R\vms\wsm-default"
$CtlBin = "$W\cache\cargo\bin"; $Cfg = "$W\runtime\config\reims-ctl"
$Api = 'http://127.0.0.1:17421'
$Scratch = Join-Path $env:TEMP 'wsm-amd-deploy'
$kextTgz = Join-Path $Kexts 'WsmFsClient.kext.tgz'
$busTgz = Join-Path $Kexts 'WsmBus.kext.tgz'
$injectSh = Join-Path $Kexts 'inject-kext.sh'
$step = 0
function Step($t) { $script:step++; Write-Host ("`n[{0}] {1}" -f $script:step, $t) -ForegroundColor Cyan }
function Do-It([string]$what, [scriptblock]$sb) {
    if ($DryRun) { Write-Host "  [dry-run] $what" -ForegroundColor Yellow } else { Write-Host "  $what"; & $sb }
}
function Need($p, $what) { if (-not (Test-Path $p)) { throw "missing $what : $p" } }
function Wait-Ssh([int]$seconds = 600) {
    $end = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $end) {
        ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo up' 2>$null | Out-Null
        if ($LASTEXITCODE -eq 0) { return $true }
        Start-Sleep 5
    }
    return $false
}
function Stop-Mac {
    try { Invoke-RestMethod -Headers (Wsm-Auth) -Method Post "$Api/api/vm/stop" -TimeoutSec 300 | Out-Null } catch { Write-Host "  stop: $($_.Exception.Message)" }
    for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
    if (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue) { throw 'QEMU is still running after the stop; nothing was changed after this point' }
}

Step 'preflight (read-only)'
if ($Gpu -notmatch '^[0-9a-fA-F]{4}:[0-9a-fA-F]{4}$') { throw "-Gpu must look like 1002:731f" }
Need "$Qemu\bin\qemu-system-x86_64.exe" 'the new QEMU build'
Need "$CtlDir\reims-ctl.exe" 'reims-ctl e32ef4a'
Need "$CtlDir\reims-util.exe" 'reims-util e32ef4a'
Need $kextTgz 'WsmFsClient.kext.tgz'
Need $injectSh 'inject-kext.sh'
if ($WithBus) { Need $busTgz 'WsmBus.kext.tgz' }
Need "$Q\current\bin\wsmfuse.dll" 'the installed wsmfuse.dll'
Need "$V\vm.toml" 'the Mac (vm.toml)'
Need "$V\opencore.qcow2" 'the Mac (opencore.qcow2)'
foreach ($b in 'qemu\current.pre-gpuswap') { if (Test-Path "$R\$b") { throw "already deployed: $R\$b exists (run rollback.ps1 first)" } }
if (Test-Path "$V\vm.toml.pre-gpuswap") { throw "already deployed: $V\vm.toml.pre-gpuswap exists (run rollback.ps1 first)" }
# The fixed WsmFsClient: it waits for the kernel to number the VFS operations (cold-boot panic 'vfs_fsadd: bad operation').
$x = Join-Path $Scratch 'kextcheck'
if (Test-Path $x) { Remove-Item $x -Recurse -Force }
New-Item -ItemType Directory $x | Out-Null
& "$env:SystemRoot\System32\tar.exe" -xzf $kextTgz -C $x
$bin = Get-ChildItem $x -Recurse -Filter WsmFsClient -File | Where-Object { $_.FullName -match 'MacOS' } | Select-Object -First 1
if (-not $bin) { throw 'WsmFsClient binary not found inside the tgz' }
$bytes = [IO.File]::ReadAllBytes($bin.FullName)
if (-not ([Text.Encoding]::ASCII.GetString($bytes)).Contains('wsmfs_vfsrdy')) { throw 'this WsmFsClient is NOT the fixed build (no VFS wait): refusing' }
Write-Host '  WsmFsClient.kext: fixed build (VFS wait present)'
$vmReal = (Get-Item $V).LinkTarget; if (-not $vmReal) { $vmReal = (Get-Item $V).FullName }
foreach ($d in @("$env:SystemDrive\", ([IO.Path]::GetPathRoot($vmReal)))) {
    $free = (Get-PSDrive -Name $d.Substring(0, 1)).Free / 1GB
    Write-Host ("  free on {0} {1:N1} GB" -f $d, $free)
    if ($free -lt $MinFreeGB) { throw "less than $MinFreeGB GB free on $d" }
}
try { $st = Invoke-RestMethod -Headers (Wsm-Auth) "$Api/api/vm/status" -TimeoutSec 10; Write-Host "  wsmd answers, Mac state: $($st.state)" } catch { Write-Host '  wsmd does not answer (Mac may be stopped already)' }
if (Test-Path "$W\runtime\config\no-autopause") { Write-Host '  NOTE: runtime\config\no-autopause exists: another session may be using the Mac' -ForegroundColor Yellow }

Step 'stop the Mac cleanly'
Do-It 'POST /api/vm/stop and wait for QEMU to exit' { Stop-Mac }

Step 'backups (.pre-gpuswap)'
Do-It "qemu\current -> qemu\current.pre-gpuswap" { Rename-Item "$Q\current" 'current.pre-gpuswap' }
Do-It "vm.toml, opencore.qcow2, OVMF_VARS.fd -> *.pre-gpuswap" {
    foreach ($f in 'vm.toml', 'opencore.qcow2', 'OVMF_VARS.fd') { if (Test-Path "$V\$f") { Copy-Item "$V\$f" "$V\$f.pre-gpuswap" } }
}
Do-It "reims-ctl.exe, reims-util.exe -> *.pre-gpuswap; config\reims-ctl -> config\reims-ctl.pre-gpuswap" {
    foreach ($f in 'reims-ctl.exe', 'reims-util.exe') { if (Test-Path "$CtlBin\$f") { Copy-Item "$CtlBin\$f" "$CtlBin\$f.pre-gpuswap" } }
    if (Test-Path $Cfg) { Copy-Item $Cfg "$Cfg.pre-gpuswap" -Recurse }
}

Step 'install the newer QEMU and reims-ctl'
Do-It "copy $Qemu -> qemu\current (+ wsmfuse.dll from current.pre-gpuswap)" {
    New-Item -ItemType Directory "$Q\current" | Out-Null
    Copy-Item "$Qemu\*" "$Q\current" -Recurse -Force
    Copy-Item "$Q\current.pre-gpuswap\bin\wsmfuse.dll" "$Q\current\bin\wsmfuse.dll" -Force
}
Do-It "copy reims-ctl.exe + reims-util.exe from $CtlDir to $CtlBin" {
    Copy-Item "$CtlDir\reims-ctl.exe" "$CtlBin\reims-ctl.exe" -Force
    Copy-Item "$CtlDir\reims-util.exe" "$CtlBin\reims-util.exe" -Force
}

Step "rebuild OpenCore on a COPY with reims-ctl update-opencore"
Do-It "scratch registry in $Scratch, update-opencore, then copy the image over opencore.qcow2" {
    $sv = Join-Path $Scratch 'vm'; $sc = Join-Path $Scratch 'cfg'; $sx = Join-Path $Scratch 'xdg'
    foreach ($d in $sv, $sc, $sx) { if (Test-Path $d) { Remove-Item $d -Recurse -Force }; New-Item -ItemType Directory $d | Out-Null }
    foreach ($f in 'vm.toml', 'opencore.qcow2', 'OVMF_CODE.fd', 'OVMF_VARS.fd') { Copy-Item "$V\$f.pre-gpuswap" "$sv\$f" -ErrorAction SilentlyContinue; if (-not (Test-Path "$sv\$f")) { Copy-Item "$V\$f" "$sv\$f" -ErrorAction SilentlyContinue } }
    $t = Get-Content "$sv\vm.toml" -Raw
    $t = [regex]::Replace($t, '(?m)^disk\s*=\s*"[^"]*"', "disk = '$V\disk.qcow2'")
    Set-Content "$sv\vm.toml" $t -NoNewline
    Set-Content "$sc\vms.toml" "[[vm]]`nname = `"wsm-default`"`ndir = '$sv'`n" -NoNewline
    $env:REIMS_CTL_CONFIG_DIR = $sc; $env:XDG_DATA_HOME = $sx
    & "$CtlBin\reims-ctl.exe" update-opencore wsm-default
    if ($LASTEXITCODE -ne 0) { throw 'reims-ctl update-opencore failed' }
    Remove-Item Env:REIMS_CTL_CONFIG_DIR, Env:XDG_DATA_HOME -ErrorAction SilentlyContinue
    if ((Get-Item "$sv\opencore.qcow2").Length -lt 1MB) { throw 'the new OpenCore image looks wrong' }
    Copy-Item "$sv\opencore.qcow2" "$V\opencore.qcow2" -Force
}

Step "vm.toml: MESA_VK_DEVICE_SELECT=$Gpu"
Do-It "add it to [extra_env] (keeps REIMS_VGPU_WINDOW)" {
    $t = Get-Content "$V\vm.toml" -Raw
    $t = [regex]::Replace($t, '(?m)^MESA_VK_DEVICE_SELECT\s*=.*\r?\n?', '')
    if ($t -match '\[extra_env\]') { $t = [regex]::Replace($t, '(\[extra_env\][^\r\n]*\r?\n)', "`$1MESA_VK_DEVICE_SELECT = `"$Gpu`"`r`n") }
    else { $t = $t.TrimEnd() + "`r`n`r`n[extra_env]`r`nMESA_VK_DEVICE_SELECT = `"$Gpu`"`r`n" }
    Set-Content "$V\vm.toml" $t -NoNewline
}

Step 'start the Mac (new QEMU, new OpenCore without the wsm kexts yet)'
Do-It 'POST /api/vm/start, wait for ssh' {
    Invoke-RestMethod -Headers (Wsm-Auth) -Method Post "$Api/api/vm/start" -TimeoutSec 300 | Out-Null
    if (-not (Wait-Ssh 900)) { throw 'the Mac did not answer ssh in 15 minutes: run rollback.ps1' }
}

Step 'inject the kexts from inside the Mac, reboot once'
Do-It 'scp kexts + inject-kext.sh, run inject-kext.sh (retries until the OpenCore EFI shows up), reboot' {
    $files = @($kextTgz, $injectSh); if ($WithBus) { $files += $busTgz }
    scp -q @files 'wsm:/tmp/'
    $cmd = 'cd /tmp && tar xzf WsmFsClient.kext.tgz'
    if ($WithBus) { $cmd += ' && tar xzf WsmBus.kext.tgz' }
    $cmd += ' && for i in 1 2 3 4 5 6 7 8 9 10; do sudo -n bash inject-kext.sh /tmp/WsmFsClient.kext && break; sleep 6; done'
    if ($WithBus) { $cmd += ' && sudo -n bash inject-kext.sh /tmp/WsmBus.kext' }
    ssh wsm $cmd
    if ($LASTEXITCODE -ne 0) { throw 'kext injection failed: run rollback.ps1' }
    ssh wsm 'sudo -n shutdown -r now' 2>$null | Out-Null
    Start-Sleep 40
    if (-not (Wait-Ssh 900)) { throw 'the Mac did not come back after the reboot: run rollback.ps1' }
}

Step 'verify'
Do-It 'ssh, GPU, kext, mount, panics' {
    Start-Sleep 20
    $o = ssh wsm 'system_profiler SPDisplaysDataType | grep "Chipset"; kextstat | grep -c com.wsm.kext.WsmFsClient; df -h | grep -c "/Volumes/Windows"; ls /Library/Logs/DiagnosticReports 2>/dev/null | grep -ci panic'
    Write-Host ($o -join "`n")
    $ok = ($o -join ' ') -match 'AMD'
    if (-not $ok) { Write-Host '  WARNING: the Mac does not report an AMD GPU' -ForegroundColor Red }
    Write-Host '  (panic count above includes older reports; compare with before if needed)'
    Write-Host '  rollback if anything is wrong: .\rollback.ps1'
}
Write-Host "`nDone." -ForegroundColor Green
