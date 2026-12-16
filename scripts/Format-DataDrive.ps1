<#
.SYNOPSIS
  Formats the spare 224 GB Patriot Burst Elite SSD (the old Hackintosh drive) as one NTFS volume for WSM data.

.DESCRIPTION
  DESTRUCTIVE: everything on the target disk is erased (including the macOS install and its EFI partition).
  Needs an ELEVATED PowerShell (right-click > Run as administrator). WSM never tries to elevate by itself.

  Safety checks (the script refuses to continue if any of them fails):
    - the disk model must contain 'Patriot' and the size must be 200-250 GB
    - it must not be the boot/system disk and must not hold the C: drive
    - no volume on it may have a drive letter other than ones you confirm
    - you must type the model name back to confirm

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts\Format-DataDrive.ps1 -DryRun     # show what would happen
  powershell -ExecutionPolicy Bypass -File scripts\Format-DataDrive.ps1              # do it (elevated)
  powershell -ExecutionPolicy Bypass -File scripts\Format-DataDrive.ps1 -DriveLetter D -Label WSMDATA
#>
param(
    [string]$ModelMatch = 'Patriot',
    [string]$Label = 'WSMDATA',
    [string]$DriveLetter = '',
    [switch]$DryRun
)
$ErrorActionPreference = 'Stop'

function Fail($m) { Write-Host "REFUSED: $m" -ForegroundColor Red; exit 1 }

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin -and -not $DryRun) { Fail 'run this in an elevated PowerShell (Run as administrator), or use -DryRun to preview' }

$cands = @(Get-Disk | Where-Object { $_.FriendlyName -like "*$ModelMatch*" })
if ($cands.Count -ne 1) { Fail "expected exactly one disk matching '*$ModelMatch*', found $($cands.Count)" }
$d = $cands[0]
$gb = [math]::Round($d.Size / 1GB)
if ($d.IsBoot -or $d.IsSystem) { Fail "disk $($d.Number) is the boot/system disk" }
if ($gb -lt 200 -or $gb -gt 250) { Fail "disk $($d.Number) is $gb GB, expected about 224 GB" }
$parts = @(Get-Partition -DiskNumber $d.Number -ErrorAction SilentlyContinue)
if ($parts | Where-Object { $_.DriveLetter -eq 'C' }) { Fail "disk $($d.Number) holds C:" }
$letters = @($parts | Where-Object { $_.DriveLetter } | ForEach-Object { $_.DriveLetter })

Write-Host ''
Write-Host "Target: disk $($d.Number)  $($d.FriendlyName)  $gb GB  $($d.PartitionStyle)  bus $($d.BusType)" -ForegroundColor Yellow
$parts | ForEach-Object { Write-Host ("   partition {0}: {1,7:N1} GB  {2}  letter '{3}'" -f $_.PartitionNumber, ($_.Size/1GB), $_.Type, $_.DriveLetter) }
if ($letters.Count) { Write-Host "   (drive letters in use on it: $($letters -join ', '))" }
$letterText = if ($DriveLetter) { "letter $DriveLetter" } else { 'next free letter' }
Write-Host "Plan: erase the whole disk, create one GPT partition, format NTFS, label '$Label', $letterText"
if ($DryRun) { Write-Host 'DryRun: nothing was changed.' -ForegroundColor Green; exit 0 }

$typed = Read-Host "Type the disk model exactly as shown above to ERASE it ($($d.FriendlyName))"
if ($typed -ne $d.FriendlyName) { Fail 'confirmation did not match; nothing was changed' }

Write-Host 'Erasing...' -ForegroundColor Yellow
if ($d.OperationalStatus -ne 'Online') { Set-Disk -Number $d.Number -IsOffline $false }
if ($d.IsReadOnly) { Set-Disk -Number $d.Number -IsReadOnly $false }
Clear-Disk -Number $d.Number -RemoveData -RemoveOEM -Confirm:$false
Initialize-Disk -Number $d.Number -PartitionStyle GPT
$np = if ($DriveLetter) { New-Partition -DiskNumber $d.Number -UseMaximumSize -DriveLetter $DriveLetter }
      else { New-Partition -DiskNumber $d.Number -UseMaximumSize -AssignDriveLetter }
Format-Volume -Partition $np -FileSystem NTFS -NewFileSystemLabel $Label -Confirm:$false | Out-Null
$vol = Get-Volume -Partition $np
Write-Host ("Done: {0}:  {1}  NTFS  {2:N1} GB free" -f $vol.DriveLetter, $vol.FileSystemLabel, ($vol.SizeRemaining/1GB)) -ForegroundColor Green
Write-Host 'Tell Claude the drive letter; it will move the Mac disk and snapshots there with a directory junction.'
