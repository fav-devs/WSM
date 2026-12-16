<#
.SYNOPSIS
  Sets the macOS guest's display size (and number of displays) for the NEXT VM start.
.DESCRIPTION
  The reims-vgpu resolution is a device property fixed at VM start (no runtime change: macOS offers a single mode and
  QEMU's VNC SetDesktopSize is refused - see docs/desktop-mode.md). This writes
  `-global reims-graphics-pci.resolution=WxH [-global reims-graphics-pci.displays=N]` into the VM's extra QEMU args,
  keeping WSM's own options (VNC on :15, zero-detect, the two QMP sockets) so wsmd leaves them alone.
  It does NOT restart anything. Stop and start WSM yourself afterwards.
.EXAMPLE
  .\set-guest-display.ps1 -Resolution 2560x1440          # sharp 1:1 on the 1440p monitor
  .\set-guest-display.ps1 -Resolution 4480x1440 -Displays 1   # span the 1440p + one 1080p monitor side by side
  .\set-guest-display.ps1 -Reset                          # back to the device default (1920x1080)
#>
param(
  [string]$Resolution,
  [ValidateRange(1,4)][int]$Displays = 1,
  [switch]$Reset,
  [switch]$DryRun,
  [string]$Vm = "wsm-default"
)
$ErrorActionPreference = "Stop"
$root = Join-Path $env:LOCALAPPDATA "Programs\WSM"
$ctl  = Join-Path $root "cache\cargo\bin\reims-ctl.exe"
$dir  = (Join-Path $root "runtime\reims-ctl\vms\$Vm").Replace('\','/')
if (-not $Reset -and $Resolution -notmatch '^\d{3,5}x\d{3,5}$') { throw "-Resolution WIDTHxHEIGHT (e.g. 2560x1440) or -Reset" }
$extra = "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M " +
         "-qmp 'unix:$dir/wsm-in.sock,server=on,wait=off' -qmp 'unix:$dir/wsm-cap.sock,server=on,wait=off'"
if (-not $Reset) {
  $extra += " -global reims-graphics-pci.resolution=$Resolution"
  if ($Displays -gt 1) { $extra += " -global reims-graphics-pci.displays=$Displays" }
}
Write-Host "reims-ctl set $Vm --extra-args `"$extra`""
if ($DryRun) { return }
& $ctl set $Vm --extra-args $extra
if ($LASTEXITCODE -ne 0) { throw "reims-ctl failed" }
Write-Host "Saved. Applies at the next VM start: stop WSM completely, start it again, then check:  ssh wsm system_profiler SPDisplaysDataType"
