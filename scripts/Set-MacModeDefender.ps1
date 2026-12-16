#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Configure Microsoft Defender for a dedicated WSM "Mac Mode" account, reversibly.

.DESCRIPTION
  This is for a PC whose owner has deliberately chosen to run it as a macOS machine
  (QEMU + WSM) and wants Defender out of the VM's way. It does two things, both
  reversible and both using Microsoft's own supported APIs:

    1. EXCLUSIONS (always applied by -Action Apply; recommended even if you keep
       Defender fully on). The VM disk and the QEMU/WSM processes are added to
       Defender's exclusion lists so the guest's file I/O is not scanned on every
       touch. This is the single biggest Defender-related VM speed-up and it does
       NOT reduce protection anywhere else on the machine. Microsoft documents
       exclusions for exactly this (virtualization hosts).

    2. SCOPED REAL-TIME OFF (opt-in, only with -DisableRealtime). Real-time,
       behaviour, script and network-file monitoring are turned off *while the
       Mac-Mode account is logged on* and turned back on at every boot, via two
       scheduled tasks. Your normal account keeps full protection. This uses
       Set-MpPreference; nothing is patched, replaced or force-killed.

  What this script DELIBERATELY DOES NOT DO (see docs/mac-mode.md for the reasoning):
    * It does not touch Tamper Protection. If Tamper Protection is on, Set-MpPreference
      is silently reverted by Windows, so -DisableRealtime refuses and tells you to
      turn Tamper Protection off yourself in Windows Security (Virus & threat
      protection > Manage settings). That toggle is UI-only by design and this script
      will not try to script around it.
    * It does not set WinDefend/WdNisSvc/WdNisDrv/Sense to Start=4, and it does not
      use `bcdedit /set safeboot` or a RunOnce boot helper. Permanently disabling the
      Defender *services* buys nothing over the per-session real-time toggle for VM
      speed, applies machine-wide (not just Mac Mode), is actively reverted by Windows
      and Tamper Protection, and the Safe-Mode boot dance risks a boot loop. If you
      truly want that, do it yourself, deliberately, with a recovery USB to hand.

  SECURITY TRADE-OFF (read this):
    * While real-time protection is off, the Mac-Mode account has no live malware
      defence. Do not use the Mac-Mode Windows account for web browsing, email, or
      downloading Windows software. Treat it as an appliance that only runs the VM.
    * Keep the exclusions even if you keep Defender on — they are safe.
    * Windows (and Windows Update / Tamper Protection) may re-enable real-time
      protection on its own at any time. That is a feature, not a bug. The scheduled
      task re-applies the off-state at the next Mac-Mode logon.

.PARAMETER Action
  Status (default): report Tamper Protection, real-time state, WSM exclusions and
  whether the scoped tasks are installed. Changes nothing.
  Apply: add the exclusions; if -DisableRealtime is also given, install the scoped
  real-time-off tasks.
  Uninstall: remove the scoped tasks, re-enable all protection now, and remove the
  exclusions this script added. Prints a reminder to turn Tamper Protection back on.

.PARAMETER DisableRealtime
  Opt in to the scoped real-time-off tasks. Requires -MacAccount and a typed
  confirmation (or -Yes). Ignored by -Action Uninstall.

.PARAMETER MacAccount
  The local Windows account used for Mac Mode (e.g. "MacMode" or "PC\MacMode").
  Real-time is turned off only while this account is logged on.

.PARAMETER ExcludePath
  Folders to exclude. Defaults to the WSM VM store if found.

.PARAMETER ExcludeProcess
  Process image names to exclude. Defaults to qemu-system-x86_64.exe and wsmd.exe.

.PARAMETER Yes
  Skip the interactive typed confirmation (for unattended runs). You still have to
  pass -DisableRealtime explicitly.

.EXAMPLE
  .\Set-MacModeDefender.ps1 -Action Status

.EXAMPLE
  # Exclusions only (safe, recommended):
  .\Set-MacModeDefender.ps1 -Action Apply

.EXAMPLE
  # Exclusions + real-time off while the MacMode account is logged on:
  .\Set-MacModeDefender.ps1 -Action Apply -DisableRealtime -MacAccount MacMode

.EXAMPLE
  .\Set-MacModeDefender.ps1 -Action Uninstall
#>
[CmdletBinding()]
param(
    [ValidateSet('Status', 'Apply', 'Uninstall')]
    [string]$Action = 'Status',
    [switch]$DisableRealtime,
    [string]$MacAccount,
    [string[]]$ExcludePath,
    [string[]]$ExcludeProcess,
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'

$TaskOff   = 'WSM Mac Mode - Defender real-time OFF (Mac account logon)'
$TaskOn    = 'WSM Mac Mode - Defender real-time ON (boot)'
$UndoDir   = Join-Path $env:ProgramData 'WSM\mac-mode'
$UndoFile  = Join-Path $UndoDir 'defender-undo.json'

function Get-DefaultExcludePaths {
    $c = @()
    $runtime = Join-Path $env:LOCALAPPDATA 'Programs\WSM\runtime\reims-ctl\vms'
    if (Test-Path $runtime) { $c += $runtime }
    return $c
}

function Get-DefaultExcludeProcesses { @('qemu-system-x86_64.exe', 'wsmd.exe') }

function Read-Undo {
    if (Test-Path $UndoFile) {
        try { return Get-Content $UndoFile -Raw | ConvertFrom-Json } catch { }
    }
    return $null
}

function Write-Undo($obj) {
    if (-not (Test-Path $UndoDir)) { New-Item -ItemType Directory -Path $UndoDir -Force | Out-Null }
    $obj | ConvertTo-Json -Depth 6 | Set-Content $UndoFile -Encoding UTF8
}

function Get-TamperState {
    try { return [bool](Get-MpComputerStatus).IsTamperProtected } catch { return $null }
}

function Show-Status {
    Write-Host '== WSM Mac Mode / Defender =='
    $tp = Get-TamperState
    Write-Host ("Tamper Protection : {0}" -f $(if ($null -eq $tp) { 'unknown' } elseif ($tp) { 'ON  (blocks Set-MpPreference)' } else { 'off' }))
    try {
        $p = Get-MpPreference
        Write-Host ("Real-time monitor : {0}" -f $(if ($p.DisableRealtimeMonitoring) { 'off' } else { 'on' }))
        Write-Host ("Behaviour monitor : {0}" -f $(if ($p.DisableBehaviorMonitoring) { 'off' } else { 'on' }))
        Write-Host  'Exclusion paths   :'
        foreach ($x in @($p.ExclusionPath))    { Write-Host "    $x" }
        Write-Host  'Exclusion procs   :'
        foreach ($x in @($p.ExclusionProcess)) { Write-Host "    $x" }
    } catch { Write-Host "Get-MpPreference failed: $($_.Exception.Message)" }
    $off = Get-ScheduledTask -TaskName $TaskOff -ErrorAction SilentlyContinue
    $on  = Get-ScheduledTask -TaskName $TaskOn  -ErrorAction SilentlyContinue
    Write-Host ("Scoped tasks      : {0}" -f $(if ($off -and $on) { 'installed' } else { 'not installed' }))
    $u = Read-Undo
    if ($u) { Write-Host ("Undo manifest     : $UndoFile") }
}

function Apply-Exclusions {
    $paths = if ($ExcludePath)    { $ExcludePath }    else { Get-DefaultExcludePaths }
    $procs = if ($ExcludeProcess) { $ExcludeProcess } else { Get-DefaultExcludeProcesses }
    if (-not $paths) {
        Write-Warning 'No VM store folder found to exclude; pass -ExcludePath explicitly if your VM disk lives elsewhere.'
    }
    $existing = @((Get-MpPreference).ExclusionPath) + @((Get-MpPreference).ExclusionProcess)
    $addedPaths = @(); $addedProcs = @()
    foreach ($p in $paths) { if ($existing -notcontains $p) { Add-MpPreference -ExclusionPath $p;    $addedPaths += $p; Write-Host "excluded path : $p" } }
    foreach ($p in $procs) { if ($existing -notcontains $p) { Add-MpPreference -ExclusionProcess $p; $addedProcs += $p; Write-Host "excluded proc : $p" } }

    $u = Read-Undo; if (-not $u) { $u = [pscustomobject]@{} }
    $u | Add-Member -NotePropertyName addedPaths     -NotePropertyValue $addedPaths -Force
    $u | Add-Member -NotePropertyName addedProcesses -NotePropertyValue $addedProcs -Force
    Write-Undo $u
}

function Install-ScopedRealtimeOff {
    if (-not $MacAccount) { throw '-DisableRealtime requires -MacAccount (the local account used for Mac Mode).' }

    $tp = Get-TamperState
    if ($tp) {
        Write-Host ''
        Write-Warning 'Tamper Protection is ON. Set-MpPreference will be reverted by Windows, so the scoped off-state would not stick.'
        Write-Host    'Turn it off yourself first: Windows Security > Virus & threat protection > Manage settings > Tamper Protection = Off.'
        Write-Host    'This script will not bypass that toggle. Re-run once it is off.'
        throw 'Tamper Protection is on; aborting -DisableRealtime.'
    }

    if (-not $Yes) {
        Write-Host ''
        Write-Host 'This will install two scheduled tasks:'
        Write-Host ("  * at logon of '{0}': turn real-time/behaviour/script/network-file monitoring OFF" -f $MacAccount)
        Write-Host  '  * at every system boot: turn them back ON'
        Write-Host  'Your other accounts keep full protection. While the Mac-Mode account is logged on there is no live malware defence.'
        Write-Host  'Re-enable immediately by rebooting or running this script with -Action Uninstall.'
        Write-Host ''
        $r = Read-Host 'Type DISABLE to proceed'
        if ($r -ne 'DISABLE') { throw 'Not confirmed; nothing changed.' }
    }

    $offCmd = 'Set-MpPreference -DisableRealtimeMonitoring $true -DisableBehaviorMonitoring $true -DisableScriptScanning $true -DisableScanningNetworkFiles $true'
    $onCmd  = 'Set-MpPreference -DisableRealtimeMonitoring $false -DisableBehaviorMonitoring $false -DisableScriptScanning $false -DisableScanningNetworkFiles $false'

    $sys = New-ScheduledTaskPrincipal -UserId 'S-1-5-18' -RunLevel Highest   # SYSTEM
    $set = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable

    $offAction  = New-ScheduledTaskAction  -Execute 'powershell.exe' -Argument "-NoProfile -WindowStyle Hidden -Command `"$offCmd`""
    $offTrigger = New-ScheduledTaskTrigger -AtLogOn -User $MacAccount
    Register-ScheduledTask -TaskName $TaskOff -Action $offAction -Trigger $offTrigger -Principal $sys -Settings $set -Force | Out-Null
    Write-Host "installed task: $TaskOff"

    $onAction  = New-ScheduledTaskAction  -Execute 'powershell.exe' -Argument "-NoProfile -WindowStyle Hidden -Command `"$onCmd`""
    $onTrigger = New-ScheduledTaskTrigger -AtStartup
    Register-ScheduledTask -TaskName $TaskOn -Action $onAction -Trigger $onTrigger -Principal $sys -Settings $set -Force | Out-Null
    Write-Host "installed task: $TaskOn"

    $u = Read-Undo; if (-not $u) { $u = [pscustomobject]@{} }
    $u | Add-Member -NotePropertyName scopedTasks -NotePropertyValue @($TaskOff, $TaskOn) -Force
    $u | Add-Member -NotePropertyName macAccount  -NotePropertyValue $MacAccount -Force
    Write-Undo $u

    Write-Host ''
    Write-Host 'Done. Real-time protection stays ON until the Mac-Mode account next logs on.'
    Write-Host 'Reminder: do not browse the web or read email from the Mac-Mode account.'
}

function Invoke-Uninstall {
    foreach ($t in @($TaskOff, $TaskOn)) {
        if (Get-ScheduledTask -TaskName $t -ErrorAction SilentlyContinue) {
            Unregister-ScheduledTask -TaskName $t -Confirm:$false
            Write-Host "removed task  : $t"
        }
    }
    $tp = Get-TamperState
    if ($tp) {
        Write-Warning 'Tamper Protection is on; Set-MpPreference to re-enable may be a no-op (Windows already enforces protection).'
    }
    try {
        Set-MpPreference -DisableRealtimeMonitoring $false -DisableBehaviorMonitoring $false -DisableScriptScanning $false -DisableScanningNetworkFiles $false
        Write-Host 'real-time/behaviour/script/network-file monitoring re-enabled.'
    } catch { Write-Warning "could not re-enable monitoring: $($_.Exception.Message)" }

    $u = Read-Undo
    if ($u) {
        foreach ($p in @($u.addedPaths))     { try { Remove-MpPreference -ExclusionPath $p    -ErrorAction Stop; Write-Host "removed path  : $p" } catch { } }
        foreach ($p in @($u.addedProcesses)) { try { Remove-MpPreference -ExclusionProcess $p -ErrorAction Stop; Write-Host "removed proc  : $p" } catch { } }
        Remove-Item $UndoFile -ErrorAction SilentlyContinue
    } else {
        Write-Host 'No undo manifest; left exclusions untouched (remove them with Remove-MpPreference if you added them by hand).'
    }
    Write-Host ''
    Write-Host 'If you had turned Tamper Protection off for this, turn it back ON now:'
    Write-Host '  Windows Security > Virus & threat protection > Manage settings > Tamper Protection = On.'
}

switch ($Action) {
    'Status'    { Show-Status }
    'Apply'     {
        Apply-Exclusions
        if ($DisableRealtime) { Install-ScopedRealtimeOff }
        else { Write-Host ''; Write-Host 'Exclusions applied. Real-time protection left ON (pass -DisableRealtime -MacAccount <name> to scope it off).' }
        Write-Host ''
        Show-Status
    }
    'Uninstall' { Invoke-Uninstall }
}
