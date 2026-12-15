# Reverts install-real-mac.ps1 (stock QEMU, vm.toml and OpenCore image restored from the backups it made).
$ErrorActionPreference = 'Stop'
# wsmd wants its access token on every request; it writes a new one each time it starts (docs/architecture.md).
function Wsm-Auth { $t = "$env:LOCALAPPDATA\WSM\api-token"; if (Test-Path $t) { @{ Authorization = 'Bearer ' + (Get-Content -Raw $t).Trim() } } else { @{} } }
$W = "$env:LOCALAPPDATA\Programs\WSM\runtime\reims-ctl"; $Q = "$W\qemu"; $V = "$W\vms\wsm-default"
try { Invoke-RestMethod -Headers (Wsm-Auth) -Method Post http://127.0.0.1:17421/api/vm/stop -TimeoutSec 240 | Out-Null } catch {}
for ($i = 0; $i -lt 60 -and (Get-Process qemu-system-x86_64 -ErrorAction SilentlyContinue); $i++) { Start-Sleep 3 }
if (Test-Path "$Q\current.orig") { Remove-Item "$Q\current" -Recurse -Force; Rename-Item "$Q\current.orig" "current" }
if (Test-Path "$V\vm.toml.pre-wsmfs") { Copy-Item "$V\vm.toml.pre-wsmfs" "$V\vm.toml" -Force }
if (Test-Path "$V\opencore.qcow2.pre-wsmfs") { Copy-Item "$V\opencore.qcow2.pre-wsmfs" "$V\opencore.qcow2" -Force }
Invoke-RestMethod -Headers (Wsm-Auth) -Method Post http://127.0.0.1:17421/api/vm/start -TimeoutSec 240 | Out-Null
"restored; the Mac is starting with the original QEMU, vm.toml and OpenCore image (the harmless LaunchDaemon file stays in the Mac)."
