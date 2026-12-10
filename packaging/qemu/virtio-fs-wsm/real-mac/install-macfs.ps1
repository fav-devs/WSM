# Installs "Mac files in Explorer" (macfs, docs/mac-in-windows.md) on the REAL Mac: the Mac's folders as a WinFsp drive in
# Explorer over the wsm-fs-pci shared memory (no network). Run it yourself in a normal PowerShell, after install-real-mac.ps1.
# Reversible: uninstall-macfs.ps1.
#   .\install-macfs.ps1 [-Bundle C:\wsmq\bundle]
# Bundle = a folder with: wsm-macfs.exe (+ wsm-macfs-probe.exe), WsmMacFS.app.tgz (WsmMacFS.app, install-macfsd.sh, uninstall-macfsd.sh,
# com.wsm.macfsd.plist), WsmFsClient.kext.tgz (the kext with the reverse user client, + mount_wsmfs), and optionally qemu\ (the patched
# QEMU that knows rev=on) and wsmfuse.dll.
# What it changes: (1) wsm-macfs.exe goes next to wsmd.exe; (2) qemu\current\bin gets the patched QEMU when the bundle has one (backup
# qemu\current.orig, as install-real-mac.ps1); (3) vm.toml: ",rev=on" on the wsm-fs-pci line (backup vm.toml.pre-macfs);
# (4) runtime\config\macfs.conf with the defaults if it is missing; (5) the OpenCore image gets the updated kext; (6) the Mac gets the
# WsmMacFS daemon (a root LaunchDaemon); (7) the old "WSM Mac" folder (wsmfs.exe, Cloud Files over SFTP) is unregistered.
# Nothing here asks for admin rights. WinFsp needs admin once to install: the script checks for it and tells you how.
param([string]$Bundle = "C:\wsmq\bundle", [string]$Root = "$env:LOCALAPPDATA\Programs\WSM")
$ErrorActionPreference = 'Stop'
$W = "$Root\runtime\reims-ctl"; $Q = "$W\qemu"; $V = "$W\vms\wsm-default"; $api = "http://127.0.0.1:17421"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$utf8 = New-Object System.Text.UTF8Encoding $false

function Test-WinFsp {
    $dir = (Get-ItemProperty -Path 'HKLM:\SOFTWARE\WOW6432Node\WinFsp' -Name InstallDir -ErrorAction SilentlyContinue).InstallDir
    return [bool]($dir -and (Test-Path (Join-Path $dir 'bin\winfsp-x64.dll')))
}
function Wait-Mac([int]$Tries = 60) {
    $ErrorActionPreference = 'Continue'      # ssh's "connection refused" on stderr is expected while the Mac boots
    for ($i = 0; $i -lt $Tries; $i++) { ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo up' 2>$null | Out-Null; if ($LASTEXITCODE -eq 0) { return $true }; Start-Sleep 10 }
    return $false
}

# 0. Checks first: nothing changes unless all of them pass.
if (-not (Test-WinFsp)) {
    "WinFsp is not installed. It is the file system driver behind the Mac drive and needs admin rights once."
    "Install it yourself, then run this script again:"
    "    winget install -e --id WinFsp.WinFsp        (or download and run the MSI from https://winfsp.dev/rel/)"
    exit 1
}
foreach ($f in 'wsm-macfs.exe', 'WsmMacFS.app.tgz', 'WsmFsClient.kext.tgz') { if (-not (Test-Path "$Bundle\$f")) { throw "bundle incomplete: $Bundle\$f not found" } }
if (-not (Test-Path "$V\vm.toml")) { throw "vm.toml not found: $V\vm.toml" }
$toml = [IO.File]::ReadAllText("$V\vm.toml")
if ($toml -notmatch '"wsm-fs-pci,') { "The VM has no wsm-fs-pci device yet. Run install-real-mac.ps1 first, then this script."; exit 1 }
$wsmd = Get-Process wsmd -ErrorAction SilentlyContinue | Where-Object { $_.Path } | Select-Object -First 1
$Bin = if ($wsmd) { Split-Path -Parent $wsmd.Path } else { "$Root\bin" }
if (-not (Test-Path "$Bin\wsmd.exe")) { throw "wsmd.exe not found in $Bin (start WSM once, or pass -Root)" }
"WSM: $Bin"

# 1. Stop the Mac (and a running Mac files service: its exe is about to be replaced).
if (Test-Path "$Bin\wsm-macfs.exe") { & "$Bin\wsm-macfs.exe" stop | Out-Null }
"stopping the Mac..."; try { Invoke-RestMethod -Method Post "$api/api/vm/stop" -TimeoutSec 240 | Out-Null } catch {}
for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
if (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue) { throw "QEMU still running" }

# 2. The service next to wsmd.
Copy-Item "$Bundle\wsm-macfs.exe" "$Bin\wsm-macfs.exe" -Force
if (Test-Path "$Bundle\wsm-macfs-probe.exe") { Copy-Item "$Bundle\wsm-macfs-probe.exe" "$Bin\wsm-macfs-probe.exe" -Force }

# 3. The patched QEMU (same layout as install-real-mac.ps1), then check that it knows rev=on before vm.toml asks for it.
if (Test-Path "$Bundle\qemu\qemu-system-x86_64.exe") {
    if (-not (Test-Path "$Q\current.orig")) { Rename-Item "$Q\current" "current.orig"; Copy-Item "$Q\current.orig" "$Q\current" -Recurse }
    Copy-Item "$Bundle\qemu\*" "$Q\current\bin\" -Force
    if (Test-Path "$Bundle\wsmfuse.dll") { Copy-Item "$Bundle\wsmfuse.dll" "$Q\current\bin\wsmfuse.dll" -Force }
}
$props = & { $ErrorActionPreference = 'Continue'; & "$Q\current\bin\qemu-system-x86_64.exe" -device 'wsm-fs-pci,help' 2>&1 | Out-String }
if ($props -notmatch '(?m)^\s*rev=') {
    "This QEMU's wsm-fs-pci has no rev property: it predates stage 2. Put the patched QEMU in $Bundle\qemu and run this again."
    "vm.toml was not changed. Starting the Mac again as it was..."
    try { Invoke-RestMethod -Method Post "$api/api/vm/start" -TimeoutSec 240 | Out-Null } catch { "Start the Mac from WSM Manager." }
    exit 1
}

# 4. vm.toml: ,rev=on on the wsm-fs-pci device (the reverse channel; docs/mac-in-windows.md, stage 2).
if ($toml -notmatch '"wsm-fs-pci,[^"]*,rev=on[,"]') {
    if (-not (Test-Path "$V\vm.toml.pre-macfs")) { Copy-Item "$V\vm.toml" "$V\vm.toml.pre-macfs" }
    $toml = [regex]::Replace($toml, '"(wsm-fs-pci,[^"]*)"', { param($m) '"' + ($m.Groups[1].Value -replace ',rev=(on|off)(?=,|$)', '') + ',rev=on"' })
    [IO.File]::WriteAllText("$V\vm.toml", $toml, $utf8)
    "vm.toml: rev=on added (backup vm.toml.pre-macfs)"
}

# 5. Settings with the defaults (WSM Manager > Files edits them later).
$cfg = "$Root\runtime\config\macfs.conf"
if (-not (Test-Path $cfg)) {
    New-Item -ItemType Directory -Force (Split-Path $cfg) | Out-Null
    [IO.File]::WriteAllText($cfg, "enabled=1`nmount=M:`nhome=1`ndisk=0`nread_only=0`nhide_mac_files=1`nuser=`n", $utf8)
    "macfs.conf: defaults written (drive M:, your Mac home folder)"
}

# 6. Start the Mac with the reverse channel.
"starting the Mac..."; Invoke-RestMethod -Method Post "$api/api/vm/start" -TimeoutSec 240 | Out-Null
if (-not (Wait-Mac)) { throw "the Mac did not come back; run uninstall-macfs.ps1" }

# 7. Kext into OpenCore (as install-real-mac.ps1) and the daemon, then reboot the Mac once so the new kext loads.
$guest = @'
#!/bin/bash
# Written by install-macfs.ps1: installs the updated kext and the WsmMacFS daemon.
set -e
cd /tmp && rm -rf /tmp/WsmFsClient.kext && tar xzf WsmFsClient.kext.tgz
sudo -n bash inject-kext.sh /tmp/WsmFsClient.kext </dev/null | tail -1
sudo -n mkdir -p /usr/local/libexec
if [ -f /tmp/mount_wsmfs ]; then sudo -n cp /tmp/mount_wsmfs /usr/local/libexec/mount_wsmfs; fi
rm -rf /tmp/wsm-macfs && mkdir -p /tmp/wsm-macfs && tar xzf /tmp/WsmMacFS.app.tgz -C /tmp/wsm-macfs
s=$(find /tmp/wsm-macfs -maxdepth 3 -name install-macfsd.sh | head -1)
[ -n "$s" ] || { echo "install-macfsd.sh not found in WsmMacFS.app.tgz"; exit 1; }
cd "$(dirname "$s")"
sudo -n bash ./install-macfsd.sh </dev/null
if [ -f ./uninstall-macfsd.sh ]; then sudo -n install -m 755 ./uninstall-macfsd.sh /usr/local/libexec/wsm-uninstall-macfsd.sh; fi
echo "daemon installed"
'@
$guestFile = Join-Path $env:TEMP 'wsm-macfs-guest.sh'
[IO.File]::WriteAllText($guestFile, ($guest -replace "`r", ''), $utf8)
Push-Location $Bundle
scp -q WsmFsClient.kext.tgz WsmMacFS.app.tgz "$here\..\inject-kext.sh" $guestFile wsm:/tmp/
Pop-Location
ssh wsm 'bash /tmp/wsm-macfs-guest.sh'
if ($LASTEXITCODE -ne 0) { throw "installing on the Mac failed (see above). The Mac is running; fix it and run this again, or run uninstall-macfs.ps1." }
"restarting the Mac so the new kext loads..."
& { $ErrorActionPreference = 'Continue'; ssh wsm 'sudo -n shutdown -r now' 2>$null | Out-Null }
Start-Sleep 20
if (-not (Wait-Mac)) { throw "the Mac did not come back after the restart; run uninstall-macfs.ps1" }

# 8. WSM starts the service by itself while macfs.conf says enabled=1; give it 10 s, then ask once. Show what it reports.
$state = ""; $asked = $false
for ($i = 0; $i -lt 30; $i++) {
    try { $s = Invoke-RestMethod "$api/api/macfs" -TimeoutSec 10 } catch { "This WSM has no /api/macfs yet (update WSM), so start Mac files from WSM Manager > Files."; break }
    if ($s.status) { $state = $s.status.state; if ($state -eq 'live' -or $s.status.guest.need_fda) { break } }
    elseif ($s.mac_running -and -not $s.running -and -not $asked -and $i -ge 5) {
        $asked = $true
        try { Invoke-RestMethod -Method Post "$api/api/macfs/start" -TimeoutSec 30 | Out-Null } catch { "WSM didn't start Mac files: $($_.ErrorDetails.Message)"; break }
    }
    Start-Sleep 2
}
if ($state) { "Mac files: $state" + $(if ($s.status.guest.need_fda) { " (Full Disk Access needed, below)" } else { "" }) }

# 9. Retire the old WSM Mac folder (wsmfs.exe, Cloud Files over SFTP). `unmount` only stops its provider; `unregister` removes the
# folder's sync root (the "WSM Mac" entry in Explorer). Neither touches a file on the Mac: the placeholders left in the folder become
# plain local files (most of them empty). WSM no longer starts wsmfs.exe.
$old = "$Bin\wsmfs.exe"
if (Test-Path $old) {
    & $old unmount | Out-Null
    for ($i = 0; $i -lt 15; $i++) { & $old status | Out-Null; if ($LASTEXITCODE -ne 0) { break }; Start-Sleep 1 }
    & $old unregister
    "The old WSM Mac folder is retired. $env:USERPROFILE\WSM-Mac now holds plain local leftovers; delete it when you no longer need it."
}

@"

One step on the Mac, once (again after every rebuild of the Mac daemon), in WSM's Mac desktop:
  System Settings > Privacy & Security > Full Disk Access > turn on WsmMacFS.
  If it isn't listed: click +, press Cmd+Shift+G, type  /Library/Application Support/WSM/WsmMacFS.app  and click Open.
  (After a rebuild, remove the old WsmMacFS entry with - first.)
  Then, from Windows:  ssh wsm 'sudo -n launchctl kickstart -k system/com.wsm.macfsd'   (or wait about a minute).
  Until then WSM Manager > Files shows "Full Disk Access needed" and Desktop, Documents and Downloads stay closed.

The Mac drive is M: unless you change it in WSM Manager > Files > Mac files in Explorer.
Optional: Windows Defender scans every Mac file opened through the drive. To skip that (files on the drive are then not
scanned when opened), run once in an elevated PowerShell:  .\defender-exclude.ps1 -Folder M:\
"@
