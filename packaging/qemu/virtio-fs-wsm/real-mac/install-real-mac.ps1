# Installs the native shared folder ("wsmfs") on the REAL Mac. Reversible: uninstall-real-mac.ps1.
#   .\install-real-mac.ps1 -Folder C:\Users\you\Code [-Bundle C:\wsmq\bundle]
# Bundle = a folder with: qemu\ (patched qemu-system-x86_64.exe, qemu-img.exe and its DLLs), wsmfuse.dll, WsmFsClient.kext.tgz (kext + mount_wsmfs + wsmfs_check)
# What it changes: (1) qemu\current is renamed qemu\current.orig and replaced by a copy overlaid with the patched files (WSM insists on that path);
# (2) vm.toml gets the wsm-fs-pci device in extra_args (backup vm.toml.pre-wsmfs); (3) the OpenCore image gets the kext (backup opencore.qcow2.pre-wsmfs);
# (4) the Mac gets /usr/local/libexec/{mount_wsmfs,wsmfs-mount.sh} and a LaunchDaemon that mounts the folder at /Volumes/Windows at every boot.
param([string]$Folder = "@", [string]$Bundle = "C:\wsmq\bundle", [int]$AttrMs = 5000)   # "@" (default): the shared folders are managed in WSM Manager > Files (runtime\config\wsmfs.conf, applied live)
$ErrorActionPreference = 'Stop'
$W = "$env:LOCALAPPDATA\Programs\WSM\runtime\reims-ctl"; $Q = "$W\qemu"; $V = "$W\vms\wsm-default"
if (-not $Folder.StartsWith("*") -and -not (Test-Path $Folder -PathType Container)) { throw "folder not found: $Folder" }   # "*" = all fixed drives, "*:C,D" = those drives
if (-not (Test-Path "$Bundle\qemu\qemu-system-x86_64.exe")) { throw "bundle not found: $Bundle" }
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
"stopping the Mac..."; try { Invoke-RestMethod -Method Post http://127.0.0.1:17421/api/vm/stop -TimeoutSec 240 | Out-Null } catch {}
for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
if (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue) { throw "QEMU still running" }
# 1. qemu\current -> current.orig + patched copy
if (-not (Test-Path "$Q\current.orig")) { Rename-Item "$Q\current" "current.orig"; Copy-Item "$Q\current.orig" "$Q\current" -Recurse }
Copy-Item "$Bundle\qemu\*" "$Q\current\bin\" -Force
Copy-Item "$Bundle\wsmfuse.dll" "$Q\current\bin\wsmfuse.dll" -Force
# 2. vm.toml
if (-not (Test-Path "$V\vm.toml.pre-wsmfs")) { Copy-Item "$V\vm.toml" "$V\vm.toml.pre-wsmfs" }
$toml = Get-Content "$V\vm.toml" -Raw
if ($toml -notmatch 'wsm-fs-pci') {
    $dll = ("$Q\current\bin\wsmfuse.dll").Replace([string][char]92, '/')
    if ($Folder -eq "@") {
        $cfg = "$W\..\config\wsmfs.conf"; New-Item -ItemType Directory -Force (Split-Path $cfg) | Out-Null
        if (-not (Test-Path $cfg)) { Set-Content $cfg "all_drives=1`nprotect_system=1`nread_only=0`n" }
        $Folder = "@" + (Resolve-Path $cfg).Path
    }
    $root = $Folder.Replace([string][char]92, '/')
    $add = "    `"-device`",`r`n    `"wsm-fs-pci,dll=$dll,root=$root,attr-ms=$AttrMs,addr=0x9`",`r`n"
    $toml = $toml -replace '(?s)(extra_args\s*=\s*\[.*?)(\r?\n\])', ('$1' + "`r`n" + $add.TrimEnd("`r","`n") + '$2')
    Set-Content "$V\vm.toml" $toml -NoNewline
}
# 3. OpenCore backup
if (-not (Test-Path "$V\opencore.qcow2.pre-wsmfs")) { Copy-Item "$V\opencore.qcow2" "$V\opencore.qcow2.pre-wsmfs" }
"starting the Mac with the new device..."; Invoke-RestMethod -Method Post http://127.0.0.1:17421/api/vm/start -TimeoutSec 240 | Out-Null
$ok = $false; for ($i = 0; $i -lt 60; $i++) { ssh -o ConnectTimeout=5 -o BatchMode=yes wsm 'echo up' 2>$null | Out-Null; if ($LASTEXITCODE -eq 0) { $ok = $true; break }; Start-Sleep 10 }
if (-not $ok) { throw "the Mac did not come back; run uninstall-real-mac.ps1" }
# 4. guest files + kext into OpenCore, then reboot the Mac once
Push-Location $Bundle
scp -q WsmFsClient.kext.tgz "$here\..\inject-kext.sh" "$here\wsmfs-mount.sh" "$here\com.wsm.wsmfs.mount.plist" wsm:/tmp/
Pop-Location
ssh wsm 'cd /tmp && tar xzf WsmFsClient.kext.tgz && sudo -n bash inject-kext.sh /tmp/WsmFsClient.kext | tail -1 && sudo -n mkdir -p /usr/local/libexec && sudo -n cp /tmp/mount_wsmfs /usr/local/libexec/mount_wsmfs && sudo -n cp /tmp/wsmfs-mount.sh /usr/local/libexec/ && sudo -n cp /tmp/com.wsm.wsmfs.mount.plist /Library/LaunchDaemons/ && sudo -n chown root:wheel /Library/LaunchDaemons/com.wsm.wsmfs.mount.plist && sudo -n chmod 644 /Library/LaunchDaemons/com.wsm.wsmfs.mount.plist; sudo -n shutdown -r now'
"The Mac is restarting; in about 2 minutes the folder appears as /Volumes/Windows."
