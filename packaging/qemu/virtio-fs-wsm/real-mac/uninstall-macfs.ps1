# Reverts install-macfs.ps1 ("Mac files in Explorer"). Run it yourself in a normal PowerShell.
#   .\uninstall-macfs.ps1 [-Bundle C:\wsmq\bundle]
# What it does: stops the Mac files service and takes wsm-macfs.exe out of WSM's folder; removes the WsmMacFS daemon from the Mac
# (uninstall-macfsd.sh, with sudo -n); takes ",rev=on" off the wsm-fs-pci line of vm.toml (or restores vm.toml.pre-macfs).
# What stays: WinFsp (remove it yourself, below), runtime\config\macfs.conf, the patched QEMU and the updated kext (with rev=off
# they behave as before; uninstall-real-mac.ps1 reverts those), and the Windows folders in macOS (wsmfs, unchanged).
param([string]$Bundle = "C:\wsmq\bundle", [string]$Root = "$env:LOCALAPPDATA\Programs\WSM")
$ErrorActionPreference = 'Stop'
$W = "$Root\runtime\reims-ctl"; $V = "$W\vms\wsm-default"; $api = "http://127.0.0.1:17421"
$utf8 = New-Object System.Text.UTF8Encoding $false
$wsmd = Get-Process wsmd -ErrorAction SilentlyContinue | Where-Object { $_.Path } | Select-Object -First 1
$Bin = if ($wsmd) { Split-Path -Parent $wsmd.Path } else { "$Root\bin" }

# 1. Stop the service and take it out of WSM's folder (WSM Manager then shows "Not installed" and WSM no longer starts it).
if (Test-Path "$Bin\wsm-macfs.exe") {
    & "$Bin\wsm-macfs.exe" stop | Out-Null
    Start-Sleep 1
    foreach ($f in 'wsm-macfs.exe', 'wsm-macfs-probe.exe') { if (Test-Path "$Bin\$f") { Remove-Item "$Bin\$f" -Force } }
    "Mac files service stopped and removed from $Bin"
}

# 2. The daemon on the Mac, while it runs: the copy install-macfs.ps1 left in /usr/local/libexec, else the one in the bundle.
$up = & { $ErrorActionPreference = 'Continue'; ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo up' 2>$null | Out-Null; $LASTEXITCODE -eq 0 }
if ($up) {
    $guest = @'
#!/bin/bash
# Written by uninstall-macfs.ps1: removes the WsmMacFS daemon.
set -e
if [ -x /usr/local/libexec/wsm-uninstall-macfsd.sh ]; then
  sudo -n bash /usr/local/libexec/wsm-uninstall-macfsd.sh </dev/null
  sudo -n rm -f /usr/local/libexec/wsm-uninstall-macfsd.sh
elif [ -f /tmp/WsmMacFS.app.tgz ]; then
  rm -rf /tmp/wsm-macfs && mkdir -p /tmp/wsm-macfs && tar xzf /tmp/WsmMacFS.app.tgz -C /tmp/wsm-macfs
  s=$(find /tmp/wsm-macfs -maxdepth 3 -name uninstall-macfsd.sh | head -1)
  [ -n "$s" ] || { echo "uninstall-macfsd.sh not found in WsmMacFS.app.tgz"; exit 1; }
  cd "$(dirname "$s")" && sudo -n bash ./uninstall-macfsd.sh </dev/null
else
  echo "no uninstall-macfsd.sh on the Mac and no WsmMacFS.app.tgz in the bundle"; exit 1
fi
echo "daemon removed"
'@
    $guestFile = Join-Path $env:TEMP 'wsm-macfs-guest-remove.sh'
    [IO.File]::WriteAllText($guestFile, ($guest -replace "`r", ''), $utf8)
    $files = @($guestFile); if (Test-Path "$Bundle\WsmMacFS.app.tgz") { $files += "$Bundle\WsmMacFS.app.tgz" }
    scp -q $files wsm:/tmp/
    ssh wsm 'bash /tmp/wsm-macfs-guest-remove.sh'
    if ($LASTEXITCODE -ne 0) { "The daemon could not be removed from the Mac (see above). Its LaunchDaemon only serves this channel; with rev=off it idles." }
} else {
    "The Mac isn't reachable over ssh, so the daemon stays there. Start macOS and run this script again to remove it."
}

# 3. vm.toml without rev=on (needs the Mac stopped: QEMU reads vm.toml at start).
$toml = [IO.File]::ReadAllText("$V\vm.toml")
if ($toml -match '"wsm-fs-pci,[^"]*,rev=on[,"]') {
    "stopping the Mac..."; try { Invoke-RestMethod -Method Post "$api/api/vm/stop" -TimeoutSec 240 | Out-Null } catch {}
    for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
    if (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue) { throw "QEMU still running" }
    $new = [regex]::Replace($toml, '"(wsm-fs-pci,[^"]*)"', { param($m) '"' + ($m.Groups[1].Value -replace ',rev=on(?=,|$)', '') + '"' })
    if ($new -match '"wsm-fs-pci,[^"]*,rev=on[,"]' -and (Test-Path "$V\vm.toml.pre-macfs")) { Copy-Item "$V\vm.toml.pre-macfs" "$V\vm.toml" -Force; "vm.toml restored from vm.toml.pre-macfs" }
    else { [IO.File]::WriteAllText("$V\vm.toml", $new, $utf8); "vm.toml: rev=on removed" }
    "starting the Mac..."; Invoke-RestMethod -Method Post "$api/api/vm/start" -TimeoutSec 240 | Out-Null
}

@"

Done. Kept: runtime\config\macfs.conf (your Mac files settings) and WinFsp.
WinFsp stays installed (other apps may use it). To remove it: Settings > Apps > Installed apps > WinFsp > Uninstall,
or in a terminal:  winget uninstall -e --id WinFsp.WinFsp   (Windows asks for admin rights).
The old WSM Mac folder (wsmfs.exe, Cloud Files) is not brought back.
"@
