#Requires -Version 5.1
<#
.SYNOPSIS
  Mac Mode: a Windows account that signs in to macOS and nothing else (docs/mac-mode.md, section C).

.DESCRIPTION
  Creates a local STANDARD account (default name "Mac"). At the Windows sign-in screen, pick it instead of your own
  account: its session runs only WSM's Mac Mode shell (wsm-macmode.exe), which starts wsmd, starts macOS and shows the
  Mac full screen. That session has no Explorer, taskbar, Start, OneDrive, startup or tray apps and no WSM Manager. A
  SYSTEM scheduled task stops optional services while it is signed in and puts every one back when it signs out (or at
  the next boot). Your own account is not changed.

  What it changes (the plan is printed first; nothing happens before you agree):
    - the new account, its profile and ONE value in its own registry (HKCU\...\Winlogon\Shell);
    - %ProgramFiles%\WSM\MacMode (a copy of wsm-macmode.exe that only administrators can change);
    - %ProgramData%\WSM\MacMode (config.json, the saved service states, logs, install.json = what to undo);
    - permissions for the new account on the WSM folder and its storage folders (D:\WSM\vms...), and deny entries so
      it cannot change programs or scripts there;
    - two scheduled tasks in \WSM;
    - only with -AutoLogin: Windows' automatic sign-in (HKLM Winlogon + the LSA secret), saved and put back on -Uninstall;
    - only with -DefenderExclusions: runs scripts\Set-MacModeDefender.ps1 -Action Apply (its own consent and undo).

  It needs an elevated PowerShell (Run as administrator) and never elevates itself. -DryRun works without one.
  Windows PowerShell 5.1 (powershell.exe) is the tested host: Get-LocalUser and friends live there.

.PARAMETER DryRun
  Print the plan (and which services would stop) and change nothing.
.PARAMETER Uninstall
  Undo everything install.json lists, after putting the services back. Deletes the account and its profile unless
  -KeepAccount (only an account this installer created is ever deleted).
.PARAMETER Repair
  Run the install again over an existing Mac Mode (new wsm-macmode.exe, config, tasks, permissions). Same as running
  the install twice; named so the intent is clear.
.PARAMETER ShowPassword
  Print the random password of the Mac account (saved encrypted for YOUR Windows account only) and exit.
.PARAMETER AccountName
  The account to create. Default: Mac. An existing account that this installer did not create is never touched.
.PARAMETER NoPassword
  Create the account without a password (anyone at this PC can then sign in to it). You must ask for this explicitly.
.PARAMETER Password
  The account's password as a SecureString (Read-Host -AsSecureString). Default: a random 24-character password.
.PARAMETER AutoLogin
  Sign in to the Mac account automatically at boot. The only HKLM change outside WSM's own keys; undone by -Uninstall.
.PARAMETER RamGiB
  VM memory in Mac Mode (GiB). At most all but 4 GiB of this PC. 0 = the VM's normal size. Applied only in Mac Mode;
  the next start outside Mac Mode puts the normal size back.
.PARAMETER Cpus
  VM processors in Mac Mode. 0 = unchanged.
.PARAMETER StopServices
  More services (names or patterns like Xbl*) to stop in Mac Mode, besides the default list.
.PARAMETER KeepServices
  Services of the default list to leave alone.
.PARAMETER NoDefaultServices
  Do not use the default list (only -StopServices).
.PARAMETER ServiceMode
  disable (default): set each service to Disabled for the session, so nothing restarts it, then stop it; the saved
  start type comes back at sign-out. stop: stop only (a trigger-start service may come back).
.PARAMETER WsmRoot
  The WSM folder. Default: your WSM Manager storage choice (%LOCALAPPDATA%\WSM\root.txt), else
  %LOCALAPPDATA%\Programs\WSM.
.PARAMETER BinDir
  The folder holding wsmd.exe and wsm-macmode.exe. Default: <WsmRoot>\bin (or build\native\bin).
.PARAMETER Scale
  Mac display scale: fit (default), fill, integer, native.
.PARAMETER Presenter
  exclusive (default): the exclusive-fullscreen / independent-flip presenter (docs/mac-mode.md section B) where wsmd has
  it; borderless: the ordinary borderless full-screen window.
.PARAMETER ShutdownTimeoutS
  How long the shell waits for macOS to shut down before it asks you (15..1800, default 180).
.PARAMETER DefenderExclusions
  Also run scripts\Set-MacModeDefender.ps1 -Action Apply (VM folder and QEMU/wsmd exclusions). Machine-wide; that
  script explains it and asks first. Nothing else about Defender is changed here, ever.
.PARAMETER KeepAccount
  With -Uninstall: keep the account (its shell goes back to Explorer).
.PARAMETER Force
  Do not ask for confirmation. With -Uninstall: go on even if some service could not be put back. The restore task
  is removed then, so nothing retries: read %ProgramData%\WSM\MacMode\services.log first and set those services back
  yourself (services.msc).

.EXAMPLE
  .\Install-MacMode.ps1 -DryRun -RamGiB 24
.EXAMPLE
  .\Install-MacMode.ps1 -RamGiB 24 -StopServices 'AdobeARMservice' -KeepServices Spooler
.EXAMPLE
  .\Install-MacMode.ps1 -ShowPassword
.EXAMPLE
  .\Install-MacMode.ps1 -Uninstall
#>
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidUsingWriteHost', '', Justification = 'Interactive installer: the plan and the questions are for the person at the console.')]
[CmdletBinding()]
param(
    [switch]$DryRun,
    [switch]$Uninstall,
    [switch]$Repair,
    [switch]$ShowPassword,
    [string]$AccountName = 'Mac',
    [switch]$NoPassword,
    [Security.SecureString]$Password,
    [switch]$AutoLogin,
    [ValidateRange(0, 4096)][int]$RamGiB = 0,
    [ValidateRange(0, 1024)][int]$Cpus = 0,
    [string[]]$StopServices = @(),
    [string[]]$KeepServices = @(),
    [switch]$NoDefaultServices,
    [ValidateSet('disable', 'stop')][string]$ServiceMode = 'disable',
    [string]$WsmRoot,
    [string]$BinDir,
    [ValidateSet('fit', 'fill', 'integer', 'native')][string]$Scale = 'fit',
    [ValidateSet('exclusive', 'borderless')][string]$Presenter = 'exclusive',
    [ValidateRange(15, 1800)][int]$ShutdownTimeoutS = 180,
    [switch]$DefenderExclusions,
    [switch]$KeepAccount,
    [switch]$Force
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
. (Join-Path $PSScriptRoot 'mac-mode\MacMode.Common.ps1')

$ProgramFilesDir = Join-Path $env:ProgramFiles 'WSM\MacMode'
$DataDir = Join-Path $env:ProgramData 'WSM\MacMode'
$ManifestFile = Join-Path $DataDir 'install.json'
$PasswordFile = Join-Path $env:LOCALAPPDATA 'WSM\mac-mode-password.dpapi'
$TrimTask = 'Mac Mode - trim services'
$RestoreTask = 'Mac Mode - restore services'
$HiveMount = 'WSM-MacMode'
$WinlogonKey = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
$ShellSubKey = 'Software\Microsoft\Windows NT\CurrentVersion\Winlogon'
$DefenderScript = Join-Path $PSScriptRoot 'Set-MacModeDefender.ps1'

# ---------------------------------------------------------------- native helpers (profile creation, LSA secret)
$native = @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security;
using System.Text;
public static class WsmMacModeNative {
    [DllImport("userenv.dll", CharSet = CharSet.Unicode)]
    static extern int CreateProfile(string sid, string name, StringBuilder path, uint cch);
    // Creates the profile folder and NTUSER.DAT of an account that never signed in. null: it exists already.
    public static string NewProfile(string sid, string name) {
        var sb = new StringBuilder(260);
        int hr = CreateProfile(sid, name, sb, (uint)sb.Capacity);
        if (hr == unchecked((int)0x800700B7)) return null;
        if (hr != 0) Marshal.ThrowExceptionForHR(hr);
        return sb.ToString();
    }
    [StructLayout(LayoutKind.Sequential)] struct LSA_UNICODE_STRING { public ushort Length; public ushort MaximumLength; public IntPtr Buffer; }
    [StructLayout(LayoutKind.Sequential)] struct LSA_OBJECT_ATTRIBUTES { public int Length; public IntPtr RootDirectory; public IntPtr ObjectName; public uint Attributes; public IntPtr SecurityDescriptor; public IntPtr SecurityQualityOfService; }
    [DllImport("advapi32.dll")] static extern uint LsaOpenPolicy(IntPtr system, ref LSA_OBJECT_ATTRIBUTES attrs, uint access, out IntPtr handle);
    [DllImport("advapi32.dll")] static extern uint LsaStorePrivateData(IntPtr policy, ref LSA_UNICODE_STRING key, IntPtr data);
    [DllImport("advapi32.dll")] static extern uint LsaRetrievePrivateData(IntPtr policy, ref LSA_UNICODE_STRING key, out IntPtr data);
    [DllImport("advapi32.dll")] static extern uint LsaFreeMemory(IntPtr p);
    [DllImport("advapi32.dll")] static extern uint LsaClose(IntPtr h);
    [DllImport("advapi32.dll")] static extern int LsaNtStatusToWinError(uint status);
    static IntPtr Open() {
        var oa = new LSA_OBJECT_ATTRIBUTES();
        oa.Length = Marshal.SizeOf(typeof(LSA_OBJECT_ATTRIBUTES));
        IntPtr h;
        uint st = LsaOpenPolicy(IntPtr.Zero, ref oa, 0x4 | 0x20, out h);   // POLICY_GET_PRIVATE_INFORMATION | POLICY_CREATE_SECRET
        if (st != 0) throw new Win32Exception(LsaNtStatusToWinError(st));
        return h;
    }
    static LSA_UNICODE_STRING Key(string name, out IntPtr buf) {
        buf = Marshal.StringToHGlobalUni(name);
        var k = new LSA_UNICODE_STRING();
        k.Buffer = buf; k.Length = (ushort)(name.Length * 2); k.MaximumLength = (ushort)(name.Length * 2 + 2);
        return k;
    }
    // Whether the secret exists. Its value is wiped from memory unread.
    public static bool SecretExists(string name) {
        IntPtr kb; IntPtr h = Open(); var k = Key(name, out kb);
        try {
            IntPtr data;
            uint st = LsaRetrievePrivateData(h, ref k, out data);
            if (data != IntPtr.Zero) {
                var s = (LSA_UNICODE_STRING)Marshal.PtrToStructure(data, typeof(LSA_UNICODE_STRING));
                if (s.Buffer != IntPtr.Zero) for (int i = 0; i < s.Length; i++) Marshal.WriteByte(s.Buffer, i, 0);
                LsaFreeMemory(data);
            }
            return st == 0;
        } finally { Marshal.FreeHGlobal(kb); LsaClose(h); }
    }
    // Stores the secret; null deletes it.
    public static void StoreSecret(string name, SecureString value) {
        IntPtr kb; IntPtr h = Open(); var k = Key(name, out kb);
        IntPtr vb = IntPtr.Zero, vs = IntPtr.Zero;
        try {
            if (value != null) {
                vb = Marshal.SecureStringToGlobalAllocUnicode(value);
                var v = new LSA_UNICODE_STRING();
                v.Buffer = vb; v.Length = (ushort)(value.Length * 2); v.MaximumLength = (ushort)(value.Length * 2 + 2);
                vs = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(LSA_UNICODE_STRING)));
                Marshal.StructureToPtr(v, vs, false);
            }
            uint st = LsaStorePrivateData(h, ref k, vs);
            if (st != 0 && !(value == null && st == 0xC0000034)) throw new Win32Exception(LsaNtStatusToWinError(st));
        } finally {
            if (vb != IntPtr.Zero) Marshal.ZeroFreeGlobalAllocUnicode(vb);
            if (vs != IntPtr.Zero) Marshal.FreeHGlobal(vs);
            Marshal.FreeHGlobal(kb);
            LsaClose(h);
        }
    }
}
'@

function Initialize-Native {
    if (-not ('WsmMacModeNative' -as [type])) { Add-Type -TypeDefinition $native -Language CSharp }
}

# ---------------------------------------------------------------- small helpers
function Write-Step([string]$Text) { Write-Host "  - $Text" }

function Test-Elevated {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Invoke-Native([string]$File, [string[]]$Arguments, [switch]$AllowFail) {
    # Windows PowerShell 5.1 turns a native program's stderr into a terminating error under 'Stop': not here.
    $ErrorActionPreference = 'Continue'
    $out = & $File @Arguments 2>&1
    if ($LASTEXITCODE -ne 0 -and -not $AllowFail) { throw "$File $($Arguments -join ' ') failed ($LASTEXITCODE): $($out -join ' ')" }
    return $LASTEXITCODE
}

function Write-Utf8File([string]$Path, [string]$Text) {
    # No BOM: wsm-macmode.exe and wsmd read these files with a strict JSON parser.
    $tmp = "$Path.tmp"
    [IO.File]::WriteAllText($tmp, $Text, [Text.UTF8Encoding]::new($false))
    Move-Item -LiteralPath $tmp -Destination $Path -Force
}

function Read-Manifest {
    if (-not (Test-Path -LiteralPath $ManifestFile)) { return $null }
    return ConvertFrom-MacModeManifestJson -Json ([IO.File]::ReadAllText($ManifestFile))
}

function Save-Manifest([hashtable]$Manifest) {
    Write-Utf8File -Path $ManifestFile -Text (ConvertTo-MacModeManifestJson -Manifest $Manifest)
}

function Get-RegValue([string]$Key, [string]$Name) {
    $item = Get-ItemProperty -LiteralPath $Key -Name $Name -ErrorAction SilentlyContinue
    if ($null -eq $item) { return $null }
    return [string]$item.$Name
}

function Resolve-WsmRoot {
    if ($WsmRoot) { return (Get-MacModeNormalPath $WsmRoot) }
    $choice = Join-Path $env:LOCALAPPDATA 'WSM\root.txt'
    if (Test-Path -LiteralPath $choice) {
        $line = (Get-Content -LiteralPath $choice -TotalCount 1)
        if ($line -and $line.Trim()) { return (Get-MacModeNormalPath $line.Trim()) }
    }
    foreach ($c in @((Join-Path $env:LOCALAPPDATA 'Programs\WSM'), (Join-Path $env:LOCALAPPDATA 'WSM'))) {
        if (Test-Path -LiteralPath $c) { return $c }
    }
    return (Join-Path $env:LOCALAPPDATA 'Programs\WSM')
}

function Resolve-BinDir([string]$Root) {
    if ($BinDir) { return (Get-MacModeNormalPath $BinDir) }
    foreach ($c in @((Join-Path $Root 'bin'), (Join-Path $Root 'build\native\bin'), $Root)) {
        if (Test-Path -LiteralPath (Join-Path $c 'wsmd.exe')) { return $c }
    }
    return (Join-Path $Root 'bin')
}

# The storage folders WSM's junctions point to (Manager > Storage puts the VM on another drive).
function Get-StorageLink([string]$Root) {
    $out = @()
    foreach ($rel in @('runtime\reims-ctl\vms', 'runtime\reims-ctl\installers', 'cache\tmp')) {
        $p = Join-Path $Root $rel
        $item = Get-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue
        if ($null -eq $item) { continue }
        $target = $null
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            $t = @($item.Target) | Select-Object -First 1
            if ($t) { $target = [string]$t }
        }
        $out += [pscustomobject]@{ Source = $p; Target = $target }
    }
    return $out
}

# Every program or script file under Root (not through junctions: the storage folders hold disks, not programs).
function Find-CodeFile([string]$Root) {
    $files = [System.Collections.Generic.List[string]]::new()
    $gitDirs = [System.Collections.Generic.List[string]]::new()
    $stack = [System.Collections.Generic.Stack[string]]::new()
    $stack.Push($Root)
    $seen = 0
    while ($stack.Count -gt 0) {
        $d = $stack.Pop()
        $di = [IO.DirectoryInfo]::new($d)
        try { $entries = $di.GetFileSystemInfos() } catch { continue }
        foreach ($e in $entries) {
            if ($e -is [IO.DirectoryInfo]) {
                if ($e.Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }
                if ($e.Name -ieq '.git') { $gitDirs.Add($e.FullName); continue }
                $stack.Push($e.FullName)
            } elseif (Test-MacModeCodeFile $e.Name) {
                $files.Add($e.FullName)
            }
        }
        if (++$seen -gt 100000) { Write-Warning "Stopped scanning $Root after 100000 folders."; break }
    }
    return [pscustomobject]@{ Files = $files.ToArray(); GitDirs = $gitDirs.ToArray() }
}

function Get-ProfilePath([string]$Sid) {
    return Get-RegValue -Key "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$Sid" -Name 'ProfileImagePath'
}

function Test-AccountSignedIn([string]$Name) {
    $who = "$env:COMPUTERNAME\$Name"
    $procs = @(Get-Process -IncludeUserName -ErrorAction SilentlyContinue | Where-Object { $_.UserName -ieq $who })
    return ($procs.Count -gt 0)
}

function Test-AccountIsAdmin([string]$Sid) {
    try {
        $members = @(Get-LocalGroupMember -SID 'S-1-5-32-544' -ErrorAction Stop)
        return [bool]($members | Where-Object { $_.SID -and $_.SID.Value -eq $Sid })
    } catch {
        # Get-LocalGroupMember fails on groups that hold orphaned or cloud SIDs: ask net.exe instead.
        $name = ([Security.Principal.SecurityIdentifier]'S-1-5-32-544').Translate([Security.Principal.NTAccount]).Value.Split('\')[-1]
        $acct = ([Security.Principal.SecurityIdentifier]$Sid).Translate([Security.Principal.NTAccount]).Value.Split('\')[-1]
        $lines = & net.exe localgroup $name 2>$null
        return [bool]($lines | Where-Object { $_.Trim() -ieq $acct })
    }
}

# Opens the Mac account's own registry (HKEY_USERS\<SID> when it is signed in, else its NTUSER.DAT under a temporary
# name), runs Body with the root key, and closes it again.
function Invoke-WithUserHive([string]$Sid, [string]$ProfilePath, [scriptblock]$Body) {
    $loadedBySomeoneElse = Test-Path -LiteralPath "Registry::HKEY_USERS\$Sid"
    $mountName = $Sid
    if (-not $loadedBySomeoneElse) {
        if (Test-Path -LiteralPath "Registry::HKEY_USERS\$HiveMount") { Invoke-Native reg.exe @('unload', "HKU\$HiveMount") -AllowFail | Out-Null }
        $dat = Join-Path $ProfilePath 'NTUSER.DAT'
        if (-not (Test-Path -LiteralPath $dat)) { throw "No $dat. Sign in to '$AccountName' once, sign out, then run this again with -Repair." }
        Invoke-Native reg.exe @('load', "HKU\$HiveMount", $dat) | Out-Null
        $mountName = $HiveMount
    }
    $root = [Microsoft.Win32.Registry]::Users.OpenSubKey($mountName, $true)
    try { & $Body $root }
    finally {
        $root.Dispose()
        if (-not $loadedBySomeoneElse) {
            [GC]::Collect(); [GC]::WaitForPendingFinalizers()
            $ok = $false
            for ($i = 0; $i -lt 10 -and -not $ok; $i++) {
                $ok = ((Invoke-Native reg.exe @('unload', "HKU\$HiveMount") -AllowFail) -eq 0)
                if (-not $ok) { Start-Sleep -Milliseconds 500 }
            }
            if (-not $ok) { Write-Warning "Could not unload HKU\$HiveMount; it unloads at the next restart." }
        }
    }
}

function Get-TaskFolder([switch]$Create) {
    $svc = New-Object -ComObject Schedule.Service
    $svc.Connect()
    try { return @{ Folder = $svc.GetFolder('\WSM'); Created = $false; Service = $svc } }
    catch {
        if (-not $Create) { return $null }
        return @{ Folder = $svc.GetFolder('\').CreateFolder('WSM'); Created = $true; Service = $svc }
    }
}

function Invoke-ServiceHelper([string]$Exe, [string[]]$HelperArgs) {
    # wsm-macmode.exe is a Windows (GUI) program: Start-Process -Wait collects its exit code; --out its report.
    $out = Join-Path $env:TEMP ("wsm-macmode-" + [guid]::NewGuid().ToString('N') + '.txt')
    $quoted = @($HelperArgs + @('--out', $out) | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } })
    $p = Start-Process -FilePath $Exe -ArgumentList $quoted -Wait -PassThru -WindowStyle Hidden
    $text = ''
    if (Test-Path -LiteralPath $out) { $text = [IO.File]::ReadAllText($out); Remove-Item -LiteralPath $out -Force }
    return [pscustomobject]@{ ExitCode = $p.ExitCode; Text = $text }
}

# ---------------------------------------------------------------- -ShowPassword
if ($ShowPassword) {
    if (-not (Test-Path -LiteralPath $PasswordFile)) { Write-Host "No saved password ($PasswordFile). It exists only for a random password, for the account that installed Mac Mode."; exit 1 }
    $sec = ConvertTo-SecureString -String ([IO.File]::ReadAllText($PasswordFile).Trim())
    $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec)
    try { Write-Host "Password of '$AccountName': $([Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr))" }
    finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
    exit 0
}

if ($Uninstall -and ($Repair -or $AutoLogin -or $NoPassword -or $Password -or $DefenderExclusions)) { throw '-Uninstall takes only -AccountName, -KeepAccount, -Force and -DryRun.' }
if ($NoPassword -and $Password) { throw 'Use -NoPassword or -Password, not both.' }
$elevated = Test-Elevated
if (-not $elevated -and -not $DryRun) {
    Write-Host 'Mac Mode setup needs an elevated PowerShell (right-click > Run as administrator). Nothing was changed.'
    Write-Host 'This script does not elevate itself. -DryRun shows the plan without administrator rights.'
    exit 1
}

# ---------------------------------------------------------------- facts
$manifest = $null
try { $manifest = Read-Manifest } catch {
    Write-Host "$ManifestFile is unreadable ($($_.Exception.Message)). Nothing was changed; see docs/mac-mode.md#recovery."
    exit 1
}
if ($manifest -and $manifest.ContainsKey('account_name') -and $manifest['account_name'] -and -not $PSBoundParameters.ContainsKey('AccountName')) {
    $AccountName = [string]$manifest['account_name']
}
$user = $null
if (Test-MacModeAccountName $AccountName) { $user = Get-LocalUser -Name $AccountName -ErrorAction SilentlyContinue }
$sid = $null
if ($user) { $sid = $user.SID.Value }
$ours = [bool]($user -and $manifest -and $manifest.ContainsKey('account_sid') -and $manifest['account_sid'] -eq $sid)
$isAdminAcct = $false
if ($user -and $ours) { $isAdminAcct = Test-AccountIsAdmin $sid }
$profilePath = $null
if ($sid) { $profilePath = Get-ProfilePath $sid }

$root = Resolve-WsmRoot
$bin = Resolve-BinDir $root
if ($manifest -and $Uninstall) {
    if ($manifest.ContainsKey('wsm_root')) { $root = [string]$manifest['wsm_root'] }
    if ($manifest.ContainsKey('bin_dir')) { $bin = [string]$manifest['bin_dir'] }
}
$sourceExe = Join-Path $bin 'wsm-macmode.exe'
$installedExe = Join-Path $ProgramFilesDir 'wsm-macmode.exe'
$hostMiB = [long]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB)
$ram = Get-MacModeRamPlan -RamGiB $RamGiB -HostMiB $hostMiB
$stopList = ConvertTo-MacModeList $StopServices
$keepList = ConvertTo-MacModeList $KeepServices
foreach ($n in @($stopList + $keepList)) {
    if (-not (Test-MacModeServicePattern $n)) { throw "'$n' is not a service name or pattern (letters, digits, _ - . * ?)." }
}

$autoOther = $false
$autoPrev = $null
if ($AutoLogin) {
    Initialize-Native
    $autoPrev = [ordered]@{
        AutoAdminLogon    = Get-RegValue $WinlogonKey 'AutoAdminLogon'
        DefaultUserName   = Get-RegValue $WinlogonKey 'DefaultUserName'
        DefaultDomainName = Get-RegValue $WinlogonKey 'DefaultDomainName'
    }
    $alreadyOurs = $manifest -and $manifest.ContainsKey('autologin') -and $manifest['autologin']
    if (-not $alreadyOurs) {
        $plain = Get-RegValue $WinlogonKey 'DefaultPassword'
        $secret = $false
        if ($elevated) { $secret = [WsmMacModeNative]::SecretExists('DefaultPassword') }
        $autoOther = ($autoPrev.AutoAdminLogon -eq '1') -or ($null -ne $plain) -or $secret
    }
}

$storage = @(Get-StorageLink $root)
$targets = @($storage | Where-Object { $_.Target } | ForEach-Object { $_.Target })
$dataDirs = @((Join-Path $root 'runtime'), (Join-Path $root 'logs'), (Join-Path $root 'cache'), (Join-Path $root 'runtime\config')) + @($storage | ForEach-Object { $_.Source })
$aclRows = @()
if ($Uninstall) {
    if ($manifest -and $manifest.ContainsKey('acl')) { $aclRows = @($manifest['acl']) }
} elseif (Test-Path -LiteralPath $root) {
    $code = Find-CodeFile $root
    $planSid = $sid
    if (-not $planSid) { $planSid = 'S-1-5-21-0-0-0-1000' }   # the real SID exists once the account does
    $aclRows = Get-MacModeAclPlan -WsmRoot $root -Sid $planSid -StorageTargets $targets -CodeFiles $code.Files -CodeDirs $code.GitDirs -DataDirs $dataDirs
}

$passwordMode = 'Random'
if ($NoPassword) { $passwordMode = 'None' } elseif ($Password) { $passwordMode = 'Given' }
$mode = 'Install'
if ($Uninstall) { $mode = 'Uninstall' } elseif ($Repair -or $manifest) { $mode = 'Repair' }
$defenderDone = [bool]($manifest -and $manifest.ContainsKey('defender') -and $manifest['defender'])
$facts = @{
    Mode = $mode; Account = $AccountName; AccountExists = [bool]$user; AccountOurs = $ours; AccountIsAdmin = $isAdminAcct
    PasswordMode = $passwordMode; ProfileExists = [bool]$profilePath; WsmRoot = $root; BinDir = $bin
    ProgramFilesDir = $ProgramFilesDir; DataDir = $DataDir; StorageTargets = $targets; AclRows = $aclRows
    RamNote = $ram.Note; Cpus = $Cpus; ServiceMode = $ServiceMode; UseDefaults = -not $NoDefaultServices
    StopServices = $stopList; KeepServices = $keepList; Presenter = $Presenter
    AutoLogin = [bool]($AutoLogin -or ($Uninstall -and $manifest -and $manifest.ContainsKey('autologin') -and $manifest['autologin']))
    AutoLoginOther = $autoOther; KeepAccount = [bool]$KeepAccount
    Defender = [bool]($DefenderExclusions -or ($Uninstall -and $defenderDone))
    DefenderScript = $(if (Test-Path -LiteralPath $DefenderScript) { $DefenderScript } else { $null })
}
$plan = Get-MacModePlan -Facts $facts

# ---------------------------------------------------------------- the plan
$os = Get-CimInstance Win32_OperatingSystem
Write-Host "WSM Mac Mode ($mode)"
Write-Host "  Windows       : $($os.Caption) build $($os.BuildNumber)"
Write-Host "  Administrator : $elevated"
Write-Host "  Account       : $AccountName$(if ($user) { " (exists, $sid)" } else { ' (new)' })"
Write-Host "  WSM folder    : $root$(if (Test-Path -LiteralPath $root) { '' } else { '  NOT FOUND' })"
Write-Host "  Programs      : $bin$(if (Test-Path -LiteralPath (Join-Path $bin 'wsmd.exe')) { '' } else { '  (wsmd.exe NOT FOUND)' })"
foreach ($s in $storage) { if ($s.Target) { Write-Host "  Storage       : $($s.Source) -> $($s.Target)" } }
Write-Host ''
Write-Host 'Plan:'
foreach ($line in $plan.Steps) { Write-Step $line }

$blockers = [System.Collections.Generic.List[string]]::new()
foreach ($b in $plan.Blockers) { $blockers.Add($b) }
if (-not $Uninstall) {
    if (-not (Test-Path -LiteralPath $root)) { $blockers.Add("The WSM folder $root does not exist. Pass -WsmRoot.") }
    if (-not (Test-Path -LiteralPath (Join-Path $bin 'wsmd.exe'))) { $blockers.Add("No wsmd.exe in $bin. Pass -BinDir.") }
    if (-not (Test-Path -LiteralPath $sourceExe)) { $blockers.Add("No wsm-macmode.exe in $bin. Build or update WSM first.") }
    if ($root -match '^[A-Za-z]:\\Users\\' -and -not (Test-MacModePathUnder -Path $root -Parent $env:PUBLIC)) {
        Write-Host ''
        Write-Host "Note: the WSM folder is inside a user profile. The Mac account reaches it by its full path (Windows'"
        Write-Host '"bypass traverse checking" right), not by browsing. That works; a folder outside the profile (D:\WSM) is tidier.'
    }
}
if ($Uninstall -and -not $manifest) { $blockers.Add("Mac Mode is not installed ($ManifestFile is missing). Nothing to undo.") }
if ($blockers.Count) {
    Write-Host ''
    Write-Host 'Cannot continue:'
    foreach ($b in $blockers) { Write-Step $b }
    Write-Host 'Nothing was changed.'
    exit 1
}

if (-not $Uninstall -and (Test-Path -LiteralPath $sourceExe)) {
    # What the trim task would stop on this PC now, from a throw-away config (wsm-macmode only reads it).
    $tmpCfg = Join-Path $env:TEMP ("wsm-macmode-plan-" + [guid]::NewGuid().ToString('N') + '.json')
    Write-Utf8File -Path $tmpCfg -Text (ConvertTo-MacModeConfigJson -Account $AccountName -WsmRoot $root -BinDir $bin -ServiceMode $ServiceMode `
            -UseDefaultServices (-not $NoDefaultServices) -StopServices $stopList -KeepServices $keepList)
    try {
        $r = Invoke-ServiceHelper -Exe $sourceExe -HelperArgs @('services', 'plan', '--config', $tmpCfg)
        Write-Host ''
        Write-Host ($r.Text.TrimEnd())
    } catch { Write-Warning "Could not list the services: $($_.Exception.Message)" }
    finally { Remove-Item -LiteralPath $tmpCfg -Force -ErrorAction SilentlyContinue }
}

if ($DryRun) { Write-Host ''; Write-Host '-DryRun: nothing was changed.'; exit 0 }
if (-not $Force) {
    $a = Read-Host "`nContinue? (y/N)"
    if ($a -notmatch '^(y|yes)$') { Write-Host 'Cancelled. Nothing was changed.'; exit 0 }
}

# ================================================================ uninstall
if ($Uninstall) {
    if ($sid -and (Test-AccountSignedIn $AccountName)) {
        Write-Host "'$AccountName' is signed in. Sign it out first (in Mac Mode: Ctrl+Alt+Shift+Q), then run this again. Nothing was changed."
        exit 1
    }
    if (Test-Path -LiteralPath $installedExe) {
        $r = Invoke-ServiceHelper -Exe $installedExe -HelperArgs @('services', 'restore')
        if ($r.ExitCode -ne 0) {
            Write-Host "Some services could not be put back (exit $($r.ExitCode)); see $DataDir\services.log."
            if (-not $Force) { Write-Host 'Nothing else was changed (the boot task retries). Fix it, or run with -Force.'; exit 1 }
        } else { Write-Step 'Services: back to their saved states' }
    }
    $tf = Get-TaskFolder
    if ($tf) {
        foreach ($t in @($TrimTask, $RestoreTask)) { try { $tf.Folder.DeleteTask($t, 0); Write-Step "Removed task \WSM\$t" } catch { Write-Verbose "task $t not there" } }
        $createdFolder = $manifest.ContainsKey('task_folder_created') -and $manifest['task_folder_created']
        if ($createdFolder -and $tf.Folder.GetTasks(1).Count -eq 0 -and $tf.Folder.GetFolders(0).Count -eq 0) {
            $tf.Service.GetFolder('\').DeleteFolder('WSM', 0); Write-Step 'Removed the empty task folder \WSM'
        }
    }
    foreach ($row in $aclRows) {
        if (Test-Path -LiteralPath $row.Path) {
            Invoke-Native icacls.exe (ConvertTo-MacModeIcaclsArgs -Row $row -Remove) -AllowFail | Out-Null
        }
    }
    if ($aclRows.Count) { Write-Step "Removed $($aclRows.Count) permission entries of '$AccountName'" }
    if ($manifest.ContainsKey('autologin') -and $manifest['autologin']) {
        Initialize-Native
        $prev = $manifest['autologin_previous']
        foreach ($n in @('AutoAdminLogon', 'DefaultUserName', 'DefaultDomainName')) {
            $v = $null
            if ($prev -and $prev.PSObject.Properties.Name -contains $n) { $v = $prev.$n }
            if ($null -eq $v) { Remove-ItemProperty -LiteralPath $WinlogonKey -Name $n -ErrorAction SilentlyContinue }
            else { Set-ItemProperty -LiteralPath $WinlogonKey -Name $n -Value ([string]$v) }
        }
        [WsmMacModeNative]::StoreSecret('DefaultPassword', $null)
        Write-Step 'Automatic sign-in: back to how it was'
    }
    if ($defenderDone) {
        if (Test-Path -LiteralPath $DefenderScript) {
            $undo = $Force
            if (-not $Force) { $undo = ((Read-Host 'Also undo the Defender changes of Set-MacModeDefender.ps1 (-Action Uninstall)? (y/N)') -match '^(y|yes)$') }
            if ($undo) { & $DefenderScript -Action Uninstall }
            else { Write-Step "Defender left as it is. Later: $DefenderScript -Action Uninstall" }
        } else { Write-Step 'Defender: run scripts\Set-MacModeDefender.ps1 -Action Uninstall to remove its exclusions' }
    }
    if ($sid -and $ours) {
        if ($KeepAccount) {
            if ($profilePath) {
                Invoke-WithUserHive -Sid $sid -ProfilePath $profilePath -Body {
                    param($hive)
                    $k = $hive.OpenSubKey($ShellSubKey, $true)
                    if ($k) {
                        try {
                            $prevShell = $null
                            if ($manifest.ContainsKey('shell_previous')) { $prevShell = $manifest['shell_previous'] }
                            if ($null -eq $prevShell) { $k.DeleteValue('Shell', $false) } else { $k.SetValue('Shell', [string]$prevShell) }
                        } finally { $k.Dispose() }
                    }
                }
            }
            Write-Step "Kept '$AccountName'; its shell is Explorer again"
        } else {
            Get-CimInstance Win32_UserProfile -Filter "SID='$sid'" -ErrorAction SilentlyContinue | Remove-CimInstance
            Remove-LocalUser -SID $sid
            Write-Step "Deleted the account '$AccountName' and its profile"
            if (Test-Path -LiteralPath $PasswordFile) { Remove-Item -LiteralPath $PasswordFile -Force }
        }
    }
    if (Test-Path -LiteralPath $ProgramFilesDir) { Remove-Item -LiteralPath $ProgramFilesDir -Recurse -Force; Write-Step "Deleted $ProgramFilesDir" }
    if (Test-Path -LiteralPath $DataDir) { Remove-Item -LiteralPath $DataDir -Recurse -Force; Write-Step "Deleted $DataDir" }
    Write-Host ''
    Write-Host 'Mac Mode is removed. The VM gets its normal memory again at its next start from your account.'
    exit 0
}

# ================================================================ install / repair
if (-not $manifest) { $manifest = @{} }
$manifest['account_name'] = $AccountName
$manifest['wsm_root'] = $root
$manifest['bin_dir'] = $bin
$manifest['installed'] = (Get-Date).ToString('s')

# 1. %ProgramData%\WSM\MacMode: SYSTEM and administrators change it, everyone else reads it (the shell reads config.json).
if (-not (Test-Path -LiteralPath $DataDir)) { New-Item -ItemType Directory -Path $DataDir -Force | Out-Null }
Invoke-Native icacls.exe @($DataDir, '/inheritance:r', '/grant:r', '*S-1-5-18:(OI)(CI)F', '*S-1-5-32-544:(OI)(CI)F', '*S-1-5-32-545:(OI)(CI)RX') | Out-Null
Save-Manifest $manifest
Write-Step "Ready: $DataDir"

# 2. The program the tasks run, where only administrators can change it.
if (-not (Test-Path -LiteralPath $ProgramFilesDir)) { New-Item -ItemType Directory -Path $ProgramFilesDir -Force | Out-Null }
Copy-Item -LiteralPath $sourceExe -Destination $installedExe -Force
Write-Step "Copied wsm-macmode.exe to $ProgramFilesDir"

# 3. config.json
Write-Utf8File -Path (Join-Path $DataDir 'config.json') -Text (ConvertTo-MacModeConfigJson -Account $AccountName -WsmRoot $root -BinDir $bin `
        -ServiceMode $ServiceMode -UseDefaultServices (-not $NoDefaultServices) -StopServices $stopList -KeepServices $keepList `
        -MemoryMiB $ram.MiB -Cpus $Cpus -ShutdownTimeoutS $ShutdownTimeoutS -Scale $Scale -Presenter $Presenter)
Write-Step 'Wrote config.json'

# 4. The account
$secure = $null
if (-not $user) {
    $common = @{ Name = $AccountName; FullName = $AccountName; Description = 'WSM Mac Mode: signs in to macOS only (docs/mac-mode.md)'; AccountNeverExpires = $true }
    if ($NoPassword) {
        $user = New-LocalUser @common -NoPassword
    } else {
        if ($Password) { $secure = $Password } else { $secure = Get-MacModeRandomPassword }
        $user = New-LocalUser @common -Password $secure -PasswordNeverExpires
    }
    $sid = $user.SID.Value
    $manifest['account_sid'] = $sid
    $manifest['account_created'] = $true
    $manifest['password_mode'] = $passwordMode
    Save-Manifest $manifest
    Add-LocalGroupMember -SID 'S-1-5-32-545' -Member $user
    if ($passwordMode -eq 'Random') {
        $pwDir = Split-Path -Parent $PasswordFile
        if (-not (Test-Path -LiteralPath $pwDir)) { New-Item -ItemType Directory -Path $pwDir -Force | Out-Null }
        Write-Utf8File -Path $PasswordFile -Text (ConvertFrom-SecureString -SecureString $secure)
    }
    Write-Step "Created the standard account '$AccountName'"
}

# 5. Its profile (so its registry exists before the first sign-in)
if (-not $profilePath) {
    Initialize-Native
    [void][WsmMacModeNative]::NewProfile($sid, $AccountName)
    $profilePath = Get-ProfilePath $sid
    if (-not $profilePath) { throw "Windows did not create a profile for '$AccountName'. Sign in to it once, sign out, then run this again with -Repair." }
    Write-Step "Created the profile $profilePath"
}

# 6. Permissions on WSM's folders, now with the real SID. Old entries (an earlier install) are removed first.
if ($manifest.ContainsKey('acl')) {
    foreach ($row in @($manifest['acl'])) {
        if (Test-Path -LiteralPath $row.Path) { Invoke-Native icacls.exe (ConvertTo-MacModeIcaclsArgs -Row $row -Remove) -AllowFail | Out-Null }
    }
}
$code = Find-CodeFile $root
$aclRows = Get-MacModeAclPlan -WsmRoot $root -Sid $sid -StorageTargets $targets -CodeFiles $code.Files -CodeDirs $code.GitDirs -DataDirs $dataDirs
$manifest['acl'] = $aclRows
Save-Manifest $manifest
foreach ($row in $aclRows) {
    if (Test-Path -LiteralPath $row.Path) { Invoke-Native icacls.exe (ConvertTo-MacModeIcaclsArgs -Row $row) | Out-Null }
}
Write-Step "Set $($aclRows.Count) permission entries for '$AccountName'"

# 7. The SYSTEM tasks. The Mac account may run (not change) them.
$tf = Get-TaskFolder -Create
if ($tf.Created) { $manifest['task_folder_created'] = $true }
$sddl = Get-MacModeTaskSddl -Sid $sid
$logonUser = "$env:COMPUTERNAME\$AccountName"
[void]$tf.Folder.RegisterTask($TrimTask, (ConvertTo-MacModeTaskXml -Kind Trim -ExePath $installedExe -LogonUser $logonUser), 6, 'SYSTEM', $null, 5, $sddl)
[void]$tf.Folder.RegisterTask($RestoreTask, (ConvertTo-MacModeTaskXml -Kind Restore -ExePath $installedExe -LogonUser $logonUser), 6, 'SYSTEM', $null, 5, $sddl)
$manifest['tasks'] = @("\WSM\$TrimTask", "\WSM\$RestoreTask")
Save-Manifest $manifest
Write-Step 'Registered the two scheduled tasks'

# 8. The shell of this account only. Last, so the account becomes Mac Mode only when everything above is in place.
Invoke-WithUserHive -Sid $sid -ProfilePath $profilePath -Body {
    param($hive)
    $k = $hive.CreateSubKey($ShellSubKey)
    try {
        $prev = $k.GetValue('Shell', $null)
        if (-not $manifest.ContainsKey('shell_set')) { $manifest['shell_previous'] = $prev }
        $k.SetValue('Shell', '"' + $installedExe + '"', [Microsoft.Win32.RegistryValueKind]::String)
    } finally { $k.Dispose() }
}
$manifest['shell_set'] = $true
Save-Manifest $manifest
Write-Step "Shell of '$AccountName': wsm-macmode.exe"

# 9. Optional: automatic sign-in
if ($AutoLogin) {
    Initialize-Native
    if (-not ($manifest.ContainsKey('autologin') -and $manifest['autologin'])) { $manifest['autologin_previous'] = $autoPrev }
    if (-not $NoPassword -and $null -eq $secure) {
        if ($passwordMode -eq 'Random' -and (Test-Path -LiteralPath $PasswordFile)) { $secure = ConvertTo-SecureString -String ([IO.File]::ReadAllText($PasswordFile).Trim()) }
        elseif ($Password) { $secure = $Password }
        elseif ($manifest['password_mode'] -ne 'None') { $secure = Read-Host "Password of '$AccountName' (for automatic sign-in)" -AsSecureString }
    }
    [WsmMacModeNative]::StoreSecret('DefaultPassword', $secure)
    Set-ItemProperty -LiteralPath $WinlogonKey -Name 'DefaultUserName' -Value $AccountName
    Set-ItemProperty -LiteralPath $WinlogonKey -Name 'DefaultDomainName' -Value $env:COMPUTERNAME
    Set-ItemProperty -LiteralPath $WinlogonKey -Name 'AutoAdminLogon' -Value '1'
    $manifest['autologin'] = $true
    Save-Manifest $manifest
    Write-Step "Windows signs in to '$AccountName' automatically at boot (hold Shift while it signs in to pick another account)"
}

# 10. Optional: Defender exclusions, by the script that owns Defender (docs/mac-mode.md section A).
if ($DefenderExclusions) {
    $ex = @($targets)
    if (-not $ex.Count) { $ex = @(Join-Path $root 'runtime\reims-ctl\vms') }
    & $DefenderScript -Action Apply -ExcludePath $ex -MacAccount $AccountName
    $manifest['defender'] = $true
    Save-Manifest $manifest
}

Write-Host ''
Write-Host 'Mac Mode is ready.'
Write-Host "  Sign out of Windows, then pick '$AccountName' at the sign-in screen."
if ($passwordMode -eq 'Random' -and $manifest['account_created']) { Write-Host "  Its password: .\Install-MacMode.ps1 -ShowPassword (only from this account)" }
Write-Host '  In Mac Mode: Ctrl+Alt+Shift+M menu (shut down / restart Windows), Ctrl+Alt+Shift+Q shut the Mac down and sign out.'
Write-Host "  Service state: & '$installedExe' services status --out status.txt; Get-Content status.txt"
Write-Host '  Undo: .\Install-MacMode.ps1 -Uninstall'
