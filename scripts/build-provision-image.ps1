<#
.SYNOPSIS
  Builds the first-boot provisioning payload for a new macOS guest with built-in Windows tools only
  (.NET for PBKDF2-SHA512, IMAPI2 for the ISO). Same payload as scripts/build-provision-image.py,
  which is the tested reference: keep the two in step (docs/unattended-setup.md).

.DESCRIPTION
  Writes into -StageDir (a new or empty folder; QEMU can attach it as a virtual FAT drive, the way
  WSM attaches WSMPAYLOAD today) and, with -Iso, an ISO 9660 + Joliet image labelled WSMPROV that
  macOS Recovery mounts read-only.
  The password comes from -PasswordFile (first line) and is never written anywhere; the payload
  holds only its salted PBKDF2-SHA512 hash, plus kcpassword when -AutoLogin is given (opt-in).

.EXAMPLE
  .\build-provision-image.ps1 -StageDir $env:TEMP\wsmprov -Iso $env:TEMP\wsmprov.iso `
     -PasswordFile pw.txt -AuthorizedKeys id_ed25519.pub -Language de-CH -Locale de_CH `
     -Keyboard 'com.apple.keylayout.SwissGerman:Swiss German' -TimeZone Europe/Zurich
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $StageDir,
    [string] $Iso,
    [string] $Label = 'WSMPROV',
    [string] $User = 'wsm',
    [string] $FullName,
    [ValidateRange(501, 599)] [int] $Uid = 501,
    [switch] $NoAdmin,
    [Parameter(Mandatory)] [string] $PasswordFile,
    [ValidateRange(10000, 10000000)] [int] $Iterations = 100000,
    [string] $AuthorizedKeys,
    [string] $Language,
    [string] $Locale,
    [string] $Keyboard,
    [string] $TimeZone,
    [string] $ComputerName,
    [string] $AgentDir,
    [switch] $AutoLogin,
    [switch] $SudoNoPasswd,
    [ValidateSet('on', 'off')] [string] $Memory = 'on',
    [ValidateScript({ $_ -eq 0 -or ($_ -ge 2048 -and $_ -le 4194304) })] [int] $MemoryLimitMib = 0
)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$FirstBoot = Join-Path $Root 'src\wsm-guest\firstboot'

# Same patterns as wsm-firstboot.sh and build-provision-image.py.
function Check([string]$Key, [string]$Value, [string]$Pattern) {
    if ($Value -cnotmatch "^(?:$Pattern)$") { throw "invalid ${Key}: '$Value'" }
    $Value
}
$User = Check 'user_name' $User '[a-z][a-z0-9_-]{0,30}'
if (@('root','daemon','nobody','admin','wheel','staff','guest','everyone','sudo') -contains $User) { throw "reserved user name $User" }
if (-not $FullName) { $FullName = $User }
$FullName = Check 'user_full_name' $FullName '[^"\\\x00-\x1f\x7f]{1,128}'

$pw = (Get-Content -LiteralPath $PasswordFile -TotalCount 1 -Encoding UTF8)
if ([string]::IsNullOrEmpty($pw)) { throw 'empty password' }
$pwBytes = [Text.Encoding]::UTF8.GetBytes($pw)

if (Test-Path -LiteralPath $StageDir) {
    if (Get-ChildItem -LiteralPath $StageDir -Force) { throw "$StageDir is not empty" }
} else { New-Item -ItemType Directory -Path $StageDir | Out-Null }

function Put([string]$Name, [byte[]]$Bytes) { [IO.File]::WriteAllBytes((Join-Path $StageDir $Name), $Bytes) }

# ShadowHashData: {"SALTED-SHA512-PBKDF2": {entropy (128 bytes), iterations, salt (32 bytes)}}.
$salt = New-Object byte[] 32
[Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($salt)
$kdf = New-Object Security.Cryptography.Rfc2898DeriveBytes($pwBytes, $salt, $Iterations, [Security.Cryptography.HashAlgorithmName]::SHA512)
$entropy = $kdf.GetBytes(128)
$kdf.Dispose()
$plist = @"
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>SALTED-SHA512-PBKDF2</key>
	<dict>
		<key>entropy</key>
		<data>$([Convert]::ToBase64String($entropy))</data>
		<key>iterations</key>
		<integer>$Iterations</integer>
		<key>salt</key>
		<data>$([Convert]::ToBase64String($salt))</data>
	</dict>
</dict>
</plist>
"@
Put 'shadowhash.plist' ([Text.Encoding]::ASCII.GetBytes($plist.Replace("`r`n", "`n")))

$m = [ordered]@{
    version = '1'; user_name = $User; user_full_name = $FullName; user_uid = "$Uid"
    user_admin = $(if ($NoAdmin) { 'no' } else { 'yes' }); user_shadow_hash = 'shadowhash.plist'
}
if ($AuthorizedKeys) {
    $k = [IO.File]::ReadAllText($AuthorizedKeys).Replace("`r`n", "`n")
    if ($k -notmatch '^(ssh-ed25519|ssh-rsa|ecdsa-sha2-nistp\d+) [A-Za-z0-9+/=]+') { throw '-AuthorizedKeys is not an OpenSSH public key' }
    Put 'authorized_keys' ([Text.Encoding]::ASCII.GetBytes($k))
    $m.ssh_authorized_keys = 'authorized_keys'; $m.remote_login = 'yes'
}
if ($Language) { $m.language = Check 'language' $Language '[a-z]{2,3}(-[A-Za-z0-9]{2,8}){0,3}' }
if ($Locale) { $m.locale = Check 'locale' $Locale '[a-z]{2,3}(_[A-Za-z0-9]{2,4}){0,2}' }
if ($Keyboard) {
    $src, $name = $Keyboard.Split(':', 2)
    if (-not $name) { $name = $src.Split('.')[-1] }
    $m.keyboard_layout_name = Check 'keyboard_layout_name' $name '[A-Za-z0-9 ._()/-]{1,64}'
    $m.keyboard_input_source = Check 'keyboard_input_source' $src 'com\.apple\.keylayout\.[A-Za-z0-9._-]{1,64}'
}
if ($TimeZone) { $m.timezone = Check 'timezone' $TimeZone '[A-Za-z0-9_+-]{1,32}(/[A-Za-z0-9_+-]{1,32}){0,2}' }
if ($ComputerName) { $m.computer_name = Check 'computer_name' $ComputerName '[A-Za-z0-9][A-Za-z0-9 -]{0,62}' }
$m.install_agent = 'yes'; $m.skip_setup_assistant = 'yes'
$m.autologin = $(if ($AutoLogin) { 'yes' } else { 'no' })
if ($AutoLogin) {
    # /etc/kcpassword, as provisioner.cpp's kcpassword(): NUL-terminated, padded to 12, XORed.
    $key = [byte[]](0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F)
    $len = $pwBytes.Length + 1; if ($len % 12) { $len += 12 - ($len % 12) }
    $kc = New-Object byte[] $len
    for ($i = 0; $i -lt $len; $i++) { $b = $(if ($i -lt $pwBytes.Length) { $pwBytes[$i] } else { 0 }); $kc[$i] = $b -bxor $key[$i % $key.Length] }
    Put 'kcpassword' $kc
    $m.autologin_kcpassword = 'kcpassword'
}
$m.sudo_nopasswd = $(if ($SudoNoPasswd) { 'yes' } else { 'no' })
# adaptive memory (docs/adaptive-memory.md): on by default; wsmg sets it up once the guest tools are installed
$m.memory_adaptive = $(if ($Memory -eq 'off') { 'no' } else { 'yes' })
if ($MemoryLimitMib) { $m.memory_limit_mib = "$MemoryLimitMib" }
$text = "# WSM provisioning manifest, written by scripts/build-provision-image.ps1`n" +
        (($m.GetEnumerator() | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join "`n") + "`n"
Put 'wsm-provision.conf' ([Text.Encoding]::UTF8.GetBytes($text))   # no BOM: GetBytes adds none
foreach ($f in 'wsm-firstboot.sh', 'wsm-stage-firstboot.sh', 'com.wsm.firstboot.plist') {
    Copy-Item -LiteralPath (Join-Path $FirstBoot $f) -Destination $StageDir
}
if ($AgentDir) { Copy-Item -LiteralPath $AgentDir -Destination (Join-Path $StageDir 'agent') -Recurse }
$pw = $null; $pwBytes = $null
Write-Host "payload: $StageDir"

if ($Iso) {
    # IMAPI2 (built into Windows): ISO 9660 + Joliet (long names), read by macOS and its Recovery.
    if (-not ('WsmIsoWriter' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
public static class WsmIsoWriter {
    public static void Save(object stream, string path) {
        IStream s = (IStream)stream;
        byte[] buf = new byte[1 << 16];
        IntPtr read = Marshal.AllocHGlobal(4);
        try {
            using (var f = System.IO.File.Create(path)) {
                while (true) {
                    s.Read(buf, buf.Length, read);
                    int n = Marshal.ReadInt32(read);
                    if (n <= 0) break;
                    f.Write(buf, 0, n);
                }
            }
        } finally { Marshal.FreeHGlobal(read); }
    }
}
'@
    }
    $fsi = New-Object -ComObject IMAPI2FS.MsftFileSystemImage
    $fsi.FileSystemsToCreate = 3        # 1 = ISO 9660, 2 = Joliet
    $fsi.VolumeName = $Label
    $fsi.Root.AddTree((Resolve-Path -LiteralPath $StageDir).Path, $false)
    $img = $fsi.CreateResultImage()
    [WsmIsoWriter]::Save($img.ImageStream, $Iso)
    Write-Host "image: $Iso ($Label)"
}
