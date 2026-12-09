<#
.SYNOPSIS
  One-time, administrator-only setup for WSM's optional "LAN address" network mode.

.DESCRIPTION
  WSM never needs this for its default NAT mode. Run it yourself, in an elevated PowerShell,
  only if you want the Mac to get its own address on your network (phones, other PCs, AirPlay,
  Bonjour, inbound dev servers). It changes three things and nothing else:

    1. Npcap       - a free packet-capture driver by the Nmap project, signed by Microsoft.
                     WSM's wsm-netbridge.exe uses it to put the Mac's second network card on
                     your adapter. Npcap is not in winget and its free edition has no silent
                     installer, so this script opens https://npcap.com/#download; you run the
                     installer yourself (defaults are fine) and then run this script again.
    2. Firewall    - (-AllowFirewall) one inbound allow rule for WSM's QEMU on PRIVATE networks,
                     so forwarded ports opened to "your whole network" are reachable.
    3. Nothing else: no virtual adapter, no network bridge, no change to your adapters, no
                     change to the running Mac. Restart macOS from WSM afterwards.

  The script asks before it changes anything. -DryRun prints the plan and exits.
  It does not try to elevate itself: if you are not an administrator it stops.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\Install-NetworkBridge.ps1 -DryRun
  powershell -ExecutionPolicy Bypass -File .\Install-NetworkBridge.ps1 -AllowFirewall
#>
[CmdletBinding()]
param(
  [switch]$AllowFirewall,
  [switch]$DryRun,
  [switch]$Yes,
  [string]$WsmRoot = (Join-Path $env:LOCALAPPDATA 'Programs\WSM')
)
$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$npcap = Test-Path (Join-Path $env:SystemRoot 'System32\Npcap\wpcap.dll')
$qemu = Join-Path $WsmRoot 'runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe'

Write-Host "WSM network bridge setup"
Write-Host "  Npcap installed : $npcap"
Write-Host "  Administrator   : $isAdmin"
Write-Host "  QEMU            : $qemu ($(if (Test-Path $qemu) {'found'} else {'NOT FOUND'}))"
Write-Host ""
Write-Host "Plan:"
if (-not $npcap) { Write-Host "  - Open https://npcap.com/#download so you can install Npcap yourself (defaults are fine)" } else { Write-Host "  - Npcap is already installed: nothing to do" }
if ($AllowFirewall) { Write-Host "  - Add inbound firewall rule 'WSM QEMU (private networks)' for the QEMU above, Private profile only" }
Write-Host "  - Nothing else is changed. Restart macOS from WSM afterwards (Settings > Network)."
if ($DryRun) { Write-Host "`n-DryRun: no changes made."; return }

if (-not $isAdmin) {
  Write-Host "`nThis step needs an elevated PowerShell (Run as administrator). Nothing was changed."
  exit 1
}
if (-not $Yes) {
  $a = Read-Host "`nContinue? (y/N)"
  if ($a -notmatch '^(y|yes)$') { Write-Host "Cancelled. Nothing was changed."; return }
}

if (-not $npcap) {
  Write-Host "Opening the Npcap download page. Download and run the installer (defaults are fine),"
  Write-Host "then run this script again to finish (the firewall rule, if you asked for it)."
  Start-Process 'https://npcap.com/#download'
  if (-not $AllowFirewall) { return }
  Write-Host "Continuing with the firewall rule only."
}

if ($AllowFirewall) {
  if (-not (Test-Path $qemu)) { Write-Host "QEMU not found; skipping the firewall rule."; }
  else {
    $name = 'WSM QEMU (private networks)'
    if (Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue) { Remove-NetFirewallRule -DisplayName $name }
    New-NetFirewallRule -DisplayName $name -Direction Inbound -Action Allow -Program $qemu -Profile Private | Out-Null
    Write-Host "Firewall rule added (Private networks only)."
  }
}
Write-Host "`nDone. In WSM: Settings > Network > LAN address, pick your adapter, then restart macOS."
