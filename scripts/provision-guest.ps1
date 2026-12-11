# WSM One-Click Guest Provisioner
# Uses the locally built reims-ctl to fetch macOS directly from Apple's servers
# (no proprietary Apple binaries are redistributed with WSM) onto F:\WSM\runtime\images,
# and optionally deploys wsm-guest-agent into the running guest over SSH.
param(
    [string]$VmName = "wsm-default",
    [string]$MacOsVersion = "tahoe",
    [switch]$DeployAgent,
    [string]$GuestUser = "user",
    [int]$SshPort = 2222
)

$ErrorActionPreference = 'Stop'
. F:\WSM\env.ps1

if ($DeployAgent) {
    Write-Host "==> Deploying wsm-guest-agent to guest ($GuestUser@127.0.0.1:$SshPort)..."
    # wsm-agent (its `guest` mode is the legacy wsm-guest-agent) is built from the whole source folder by build-all.sh.
    # Preferred route: the guest payload (`wsmg install`, docs/guest-bundle.md); this is the bare-bones one.
    ssh -p $SshPort -o StrictHostKeyChecking=no "${GuestUser}@127.0.0.1" "rm -rf /tmp/wsm-guest-agent-src"
    scp -r -P $SshPort -o StrictHostKeyChecking=no `
        "F:\WSM\src\wsm-guest-agent" `
        "${GuestUser}@127.0.0.1:/tmp/wsm-guest-agent-src"
    ssh -p $SshPort -o StrictHostKeyChecking=no "${GuestUser}@127.0.0.1" "chmod +x /tmp/wsm-guest-agent-src/install-in-guest.sh && /tmp/wsm-guest-agent-src/install-in-guest.sh"
    Write-Host "==> Guest agent deployed and running!"
    exit 0
}

$reimsCtl = Get-Command reims-ctl -ErrorAction SilentlyContinue
if (-not $reimsCtl) {
    $candidate = "F:\WSM\cache\cargo\bin\reims-ctl.exe"
    if (Test-Path $candidate) { $reimsCtl = $candidate }
    else { throw "reims-ctl.exe not found yet. Wait for build-reims-vgpu.ps1 to finish." }
}

$env:XDG_DATA_HOME = "F:\WSM\runtime"
Write-Host "==> Provisioning macOS ($MacOsVersion) VM '$VmName' into F:\WSM\runtime via reims-ctl..."
& $reimsCtl create $VmName --macos $MacOsVersion --start
