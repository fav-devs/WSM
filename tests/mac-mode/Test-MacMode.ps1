#Requires -Version 5.1
<#
.SYNOPSIS
  Tests of Mac Mode's PowerShell side, no Pester and no administrator rights needed. Changes nothing on the PC.

.DESCRIPTION
  - parses scripts\Install-MacMode.ps1 and scripts\mac-mode\MacMode.Common.ps1 (syntax errors fail the run);
  - checks the pure functions of MacMode.Common.ps1: names, service patterns, lists, the RAM limit, config.json,
    the task XML and SDDL, the permission plan, the manifest round trip and the printed plan;
  - with -MacModeExe <path to wsm-macmode.exe>: runs "services plan --config" (read-only) on a throw-away config.
  - with PSScriptAnalyzer installed: reports its findings for both scripts (information only).
  The C++ side (service plan, saved-state JSON round trip, restore plan, config parser, VM size) is
  tests/wsm_mac_mode_tests.cpp.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tests\mac-mode\Test-MacMode.ps1
  powershell -ExecutionPolicy Bypass -File tests\mac-mode\Test-MacMode.ps1 -MacModeExe build\native\bin\wsm-macmode.exe
#>
[Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidUsingWriteHost', '', Justification = 'Test report for the console.')]
[CmdletBinding()]
param([string]$MacModeExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$common = Join-Path $repo 'scripts\mac-mode\MacMode.Common.ps1'
$installer = Join-Path $repo 'scripts\Install-MacMode.ps1'

$script:failed = 0
$script:passed = 0
function Assert-True([bool]$Condition, [string]$What) {
    if ($Condition) { $script:passed++ } else { $script:failed++; Write-Host "FAIL: $What" -ForegroundColor Red }
}
function Assert-Equal($Expected, $Actual, [string]$What) {
    Assert-True ($Expected -eq $Actual) "$What (expected '$Expected', got '$Actual')"
}
function Assert-Throw([scriptblock]$Body, [string]$What) {
    $threw = $false
    try { & $Body | Out-Null } catch { $threw = $true }
    Assert-True $threw "$What (expected an error)"
}

# ---- syntax
foreach ($f in @($installer, $common, $PSCommandPath)) {
    $tokens = $null; $errors = $null
    [void][Management.Automation.Language.Parser]::ParseFile($f, [ref]$tokens, [ref]$errors)
    Assert-True (@($errors).Count -eq 0) "parse $f : $(@($errors) | ForEach-Object { "$($_.Extent.StartLineNumber): $($_.Message)" })"
}

. $common

# ---- account names
foreach ($ok in @('Mac', 'Mac Mode', 'mac-mode_2', 'M')) { Assert-True (Test-MacModeAccountName $ok) "account name '$ok' is fine" }
foreach ($bad in @('', 'Administrator', 'guest', 'a/b', 'a\b', 'x:y', 'name*', 'abcdefghijklmnopqrstu', '...', 'end.', 'a@b', 'a%b')) {
    Assert-True (-not (Test-MacModeAccountName $bad)) "account name '$bad' is refused"
}

# ---- service patterns (same rule as mac_mode.hpp valid_pattern)
foreach ($ok in @('SysMain', 'Xbl*', 'Nv?ontainer*', 'edgeupdate', 'Some.Service-1_2')) { Assert-True (Test-MacModeServicePattern $ok) "pattern '$ok' is fine" }
foreach ($bad in @('', '*', '?*?', 'a b', 'a;b', 'a,b', 'svc$', ('x' * 257))) { Assert-True (-not (Test-MacModeServicePattern $bad)) "pattern '$bad' is refused" }

# ---- lists
$l = ConvertTo-MacModeList @('a, b', 'B', ' c ', $null, '', 'a')
Assert-Equal 3 $l.Count 'list: duplicates and empties dropped'
Assert-Equal 'a|b|c' ($l -join '|') 'list: order and first spelling kept'
Assert-Equal 0 (ConvertTo-MacModeList @()).Count 'list: empty stays empty'
Assert-Equal 0 (ConvertTo-MacModeList $null).Count 'list: null is empty'

# ---- RAM (mirrors wsm::macmode::limits)
$r = Get-MacModeRamPlan -RamGiB 24 -HostMiB 32768
Assert-Equal 24576 $r.MiB 'RAM: 24 of 32 GiB is allowed'
$r = Get-MacModeRamPlan -RamGiB 31 -HostMiB 32768
Assert-Equal 28672 $r.MiB 'RAM: at most all but 4 GiB'
Assert-True ($r.Note -match 'limited') 'RAM: the note says it was limited'
$r = Get-MacModeRamPlan -RamGiB 6 -HostMiB 8192
Assert-Equal 4096 $r.MiB 'RAM: small PC: the normal half is the floor of the maximum'
$r = Get-MacModeRamPlan -RamGiB 2 -HostMiB 65536
Assert-Equal 4096 $r.MiB 'RAM: at least 4 GiB'
Assert-Equal 0 (Get-MacModeRamPlan -RamGiB 0 -HostMiB 32768).MiB 'RAM: 0 keeps the normal size'

# ---- config.json (keys read by wsm::macmode::parse_config)
$json = ConvertTo-MacModeConfigJson -Account 'Mac' -WsmRoot 'D:\WSM' -BinDir 'D:\WSM\bin' -StopServices @('Foo') -KeepServices @() -MemoryMiB 24576 -Cpus 6 -Presenter borderless
$c = $json | ConvertFrom-Json
Assert-Equal 1 $c.version 'config: version'
Assert-Equal 'Mac' $c.account 'config: account'
Assert-Equal 'D:\WSM' $c.wsm_root 'config: wsm_root (backslashes survive JSON)'
Assert-Equal 'disable' $c.services.mode 'config: default service mode'
Assert-Equal $true $c.services.defaults 'config: default list on'
Assert-Equal 'Foo' (@($c.services.stop) -join ',') 'config: one-item stop list stays a list'
Assert-True ($json -match '"keep":\s*\[\s*\]') 'config: empty keep list is []'
Assert-Equal 24576 $c.memory_mib 'config: memory_mib'
Assert-Equal 'borderless' $c.presenter 'config: presenter'
Assert-Equal 180 $c.shutdown_timeout_s 'config: shutdown timeout default'
Assert-Throw { ConvertTo-MacModeConfigJson -Account 'Mac' -WsmRoot 'x' -BinDir 'y' -ServiceMode delete } 'config: unknown service mode'

# ---- tasks
$exe = 'C:\Program Files\WSM\MacMode\wsm-macmode.exe'
$x = [xml](ConvertTo-MacModeTaskXml -Kind Trim -ExePath $exe -LogonUser 'PC\Mac & Co')
$ns = @{ t = 'http://schemas.microsoft.com/windows/2004/02/mit/task' }
Assert-Equal 'PC\Mac & Co' (Select-Xml -Xml $x -XPath '//t:LogonTrigger/t:UserId' -Namespace $ns).Node.InnerText 'trim task: logon trigger user (escaped)'
Assert-Equal 'S-1-5-18' (Select-Xml -Xml $x -XPath '//t:Principal/t:UserId' -Namespace $ns).Node.InnerText 'trim task: runs as SYSTEM'
Assert-Equal "`"$exe`"" (Select-Xml -Xml $x -XPath '//t:Exec/t:Command' -Namespace $ns).Node.InnerText 'trim task: quoted program path'
Assert-Equal 'services trim' (Select-Xml -Xml $x -XPath '//t:Exec/t:Arguments' -Namespace $ns).Node.InnerText 'trim task: arguments'
$x = [xml](ConvertTo-MacModeTaskXml -Kind Restore -ExePath $exe -LogonUser 'PC\Mac')
Assert-True ($null -ne (Select-Xml -Xml $x -XPath '//t:BootTrigger' -Namespace $ns)) 'restore task: at boot'
$sub = (Select-Xml -Xml $x -XPath '//t:EventTrigger/t:Subscription' -Namespace $ns).Node.InnerText
Assert-True ($sub -match 'Microsoft-Windows-Winlogon' -and $sub -match 'EventID=7002') 'restore task: at sign-out (Winlogon 7002)'
Assert-True ($null -ne ([xml]$sub).QueryList.Query.Select) 'restore task: the subscription is valid XML'
Assert-Equal 'services restore --wait-signed-out 120' (Select-Xml -Xml $x -XPath '//t:Exec/t:Arguments' -Namespace $ns).Node.InnerText 'restore task: waits for the sign-out'
Assert-Equal 'D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;S-1-5-21-1-2-3-1001)' (Get-MacModeTaskSddl -Sid 'S-1-5-21-1-2-3-1001') 'task SDDL'
Assert-Throw { Get-MacModeTaskSddl -Sid 'S-1-1-0' } 'task SDDL: only a local account SID'

# ---- paths
Assert-True (Test-MacModePathUnder -Path 'C:\W\bin\x.exe' -Parent 'C:\W') 'path under'
Assert-True (Test-MacModePathUnder -Path 'c:\w' -Parent 'C:\W\') 'path under: same folder, case and slash'
Assert-True (-not (Test-MacModePathUnder -Path 'C:\Wx\bin' -Parent 'C:\W')) 'path under: not a prefix match'
$a = Get-MacModeAncestors -Root 'C:\W' -Dir 'C:\W\runtime\reims-ctl\qemu\bin'
Assert-Equal 'C:\W|C:\W\runtime|C:\W\runtime\reims-ctl|C:\W\runtime\reims-ctl\qemu' ($a -join '|') 'ancestors root..parent'
Assert-Equal 0 (Get-MacModeAncestors -Root 'C:\W' -Dir 'C:\W').Count 'ancestors of the root: none'
Assert-Equal 0 (Get-MacModeAncestors -Root 'C:\W' -Dir 'D:\X').Count 'ancestors outside the root: none'

# ---- permission plan
$sid = 'S-1-5-21-1-2-3-1001'
$rows = Get-MacModeAclPlan -WsmRoot 'C:\W' -Sid $sid -StorageTargets @('D:\WSM\vms') `
    -CodeFiles @('C:\W\bin\wsmd.exe', 'C:\W\bin\wsm.exe', 'C:\W\runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe', 'C:\W\setup.ps1', 'D:\elsewhere\x.exe') `
    -CodeDirs @('C:\W\.git') -DataDirs @('C:\W\runtime', 'C:\W\logs', 'C:\W\runtime\reims-ctl\vms')
function Get-Row([string]$Path, [string]$Action) { @($rows | Where-Object { $_.Path -eq $Path -and $_.Action -eq $Action }) }
Assert-Equal 1 (Get-Row 'C:\W' 'Grant').Count 'acl: modify on the root'
Assert-Equal 1 (Get-Row 'D:\WSM\vms' 'Grant').Count 'acl: modify on the storage folder'
Assert-Equal 1 (Get-Row 'C:\W\bin' 'DenyTree').Count 'acl: bin is denied as a tree'
Assert-Equal 1 (Get-Row 'C:\W\runtime\reims-ctl\qemu\current\bin' 'DenyTree').Count 'acl: qemu bin is denied as a tree'
Assert-Equal 1 (Get-Row 'C:\W\runtime\reims-ctl\qemu\current' 'DenyThis').Count 'acl: qemu folders above bin cannot be renamed'
Assert-Equal 1 (Get-Row 'C:\W\runtime' 'DenyThis').Count 'acl: runtime cannot be renamed'
Assert-Equal 0 (Get-Row 'C:\W\runtime' 'DenyTree').Count 'acl: runtime itself stays writable inside'
Assert-Equal 1 (Get-Row 'C:\W' 'DenyDir').Count 'acl: the root has code files: no new files in the root itself'
Assert-Equal 1 (Get-Row 'C:\W\setup.ps1' 'DenyFile').Count 'acl: a code file in the root is denied'
Assert-Equal 0 (Get-Row 'C:\W' 'DenyThis').Count 'acl: the root keeps only the stronger deny'
Assert-Equal 1 (Get-Row 'C:\W\.git' 'DenyTree').Count 'acl: .git is denied as a tree (hooks)'
Assert-Equal 0 @($rows | Where-Object { $_.Path -like 'D:\elsewhere*' }).Count 'acl: nothing outside the WSM folder'
Assert-True (@($rows | Where-Object { $_.Account -ne "*$sid" }).Count -eq 0) 'acl: every entry is for the Mac account only'
Assert-True (@($rows | Where-Object { $_.Rights -match '\bW\b|\bF\b|\bGW\b' }).Count -eq 0) 'acl: no broad W/F rights (W carries SYNCHRONIZE)'
$deny = (Get-Row 'C:\W\bin' 'DenyTree')[0]
Assert-Equal "C:\W\bin|/deny|*${sid}:(OI)(CI)(WD,AD,WEA,WA,D,DC,WDAC,WO)" ((ConvertTo-MacModeIcaclsArgs -Row $deny) -join '|') 'icacls deny args'
Assert-Equal "C:\W\bin|/remove:d|*$sid" ((ConvertTo-MacModeIcaclsArgs -Row $deny -Remove) -join '|') 'icacls undo deny'
$grant = (Get-Row 'C:\W' 'Grant')[0]
Assert-Equal "C:\W|/grant|*${sid}:(OI)(CI)M" ((ConvertTo-MacModeIcaclsArgs -Row $grant) -join '|') 'icacls grant args'
Assert-Equal "C:\W|/remove:g|*$sid" ((ConvertTo-MacModeIcaclsArgs -Row $grant -Remove) -join '|') 'icacls undo grant'
$bin = Get-MacModeAclPlan -WsmRoot 'C:\W' -Sid $sid -CodeFiles @('C:\W\runtime\tool.exe') -DataDirs @('C:\W\runtime\config')
Assert-Equal 1 @($bin | Where-Object { $_.Path -eq 'C:\W\runtime' -and $_.Action -eq 'DenyDir' }).Count 'acl: a code folder WSM writes inside gets DenyDir, not DenyTree'
Assert-Equal 1 @($bin | Where-Object { $_.Path -eq 'C:\W\runtime\tool.exe' -and $_.Action -eq 'DenyFile' }).Count 'acl: ... and its code files DenyFile'
$only = Get-MacModeAclPlan -WsmRoot 'C:\W' -Sid $sid
Assert-Equal 1 $only.Count 'acl: no code: only the grant'
Assert-Equal 'Grant' $only[0].Action 'acl: no code: the entry is the grant'

# ---- manifest round trip
$m = @{ account_name = 'Mac'; account_sid = $sid; acl = $rows; autologin = $true; autologin_previous = [ordered]@{ AutoAdminLogon = '0'; DefaultUserName = $null } }
$back = ConvertFrom-MacModeManifestJson -Json (ConvertTo-MacModeManifestJson -Manifest $m)
Assert-Equal 1 $back['version'] 'manifest: version written'
Assert-Equal $sid $back['account_sid'] 'manifest: sid'
Assert-Equal $rows.Count @($back['acl']).Count 'manifest: acl rows'
Assert-Equal 'C:\W\bin' (@($back['acl']) | Where-Object { $_.Action -eq 'DenyTree' -and $_.Path -eq 'C:\W\bin' }).Path 'manifest: acl row fields'
Assert-Equal "C:\W\bin|/remove:d|*$sid" ((ConvertTo-MacModeIcaclsArgs -Row (@($back['acl']) | Where-Object { $_.Path -eq 'C:\W\bin' })[0] -Remove) -join '|') 'manifest: rows from JSON undo the same way'
Assert-Equal '0' $back['autologin_previous'].AutoAdminLogon 'manifest: saved autologin values'
Assert-Equal $null $back['autologin_previous'].DefaultUserName 'manifest: a missing value stays missing'
Assert-Throw { ConvertFrom-MacModeManifestJson -Json '' } 'manifest: empty'
Assert-Throw { ConvertFrom-MacModeManifestJson -Json '{"version":2}' } 'manifest: unknown version'
Assert-Throw { ConvertFrom-MacModeManifestJson -Json '{"account_name":"Mac"}' } 'manifest: no version'
Assert-Throw { ConvertFrom-MacModeManifestJson -Json '{"version":1' } 'manifest: broken JSON'

# ---- the printed plan
$p = Get-MacModePlan -Facts @{ Mode = 'Install'; Account = 'Mac'; AccountExists = $false; ProfileExists = $false; BinDir = 'C:\W\bin'; AclRows = $rows; RamNote = '24 GiB of 32 GiB' }
Assert-Equal 0 $p.Blockers.Count 'plan: a fresh install has no blockers'
Assert-True (@($p.Steps | Where-Object { $_ -match 'random 24-character password' }).Count -eq 1) 'plan: says the password is random'
Assert-True (@($p.Steps | Where-Object { $_ -match 'Users group only' }).Count -eq 1) 'plan: standard account'
Assert-True (@($p.Steps | Where-Object { $_ -match 'Winlogon\\Shell' -and $_ -match 'Other accounts keep Explorer' }).Count -eq 1) 'plan: the shell is per account'
Assert-True (@($p.Steps | Where-Object { $_ -match '24 GiB of 32 GiB' }).Count -eq 1) 'plan: RAM'
Assert-True (@($p.Steps | Where-Object { $_ -match 'AutoAdminLogon' }).Count -eq 0) 'plan: no automatic sign-in unless asked'
$p = Get-MacModePlan -Facts @{ Account = 'Mac'; AccountExists = $true; AccountOurs = $false }
Assert-True ($p.Blockers.Count -ge 1) 'plan: an existing account that is not ours blocks'
$p = Get-MacModePlan -Facts @{ Account = 'Mac'; AccountExists = $true; AccountOurs = $true; AccountIsAdmin = $true }
Assert-True ($p.Blockers.Count -ge 1) 'plan: an administrator account blocks'
$p = Get-MacModePlan -Facts @{ Account = 'Mac'; PasswordMode = 'None' }
Assert-True (@($p.Steps | Where-Object { $_ -match 'WITHOUT a password' }).Count -eq 1) 'plan: says when there is no password'
$p = Get-MacModePlan -Facts @{ Account = 'Mac'; AutoLogin = $true; AutoLoginOther = $true }
Assert-True ($p.Blockers.Count -ge 1) 'plan: automatic sign-in of another account blocks'
$p = Get-MacModePlan -Facts @{ Account = 'Mac'; Defender = $true; DefenderScript = $null }
Assert-True ($p.Blockers.Count -ge 1) 'plan: -DefenderExclusions without Set-MacModeDefender.ps1 blocks'
$p = Get-MacModePlan -Facts @{ Account = 'a/b' }
Assert-True ($p.Blockers.Count -ge 1) 'plan: a bad account name blocks'
$p = Get-MacModePlan -Facts @{ Mode = 'Uninstall'; Account = 'Mac'; AccountExists = $true; AccountOurs = $true; AclRows = $rows }
Assert-True (@($p.Steps | Where-Object { $_ -match 'Delete the account' }).Count -eq 1) 'plan: uninstall deletes our account'
$p = Get-MacModePlan -Facts @{ Mode = 'Uninstall'; Account = 'Mac'; AccountExists = $true; AccountOurs = $true; KeepAccount = $true }
Assert-True (@($p.Steps | Where-Object { $_ -match 'Delete the account' }).Count -eq 0) 'plan: -KeepAccount keeps it'
$p = Get-MacModePlan -Facts @{ Mode = 'Uninstall'; Account = 'Mac'; AccountExists = $true; AccountOurs = $false }
Assert-True (@($p.Steps | Where-Object { $_ -match 'Delete the account' }).Count -eq 0) 'plan: uninstall never deletes an account it did not create'

# ---- random password
$sec = Get-MacModeRandomPassword
$bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec)
try { $pw = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) } finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
Assert-Equal 24 $pw.Length 'password: 24 characters'
Assert-True ($pw -cmatch '[A-Z]' -and $pw -cmatch '[a-z]' -and $pw -match '[0-9]' -and $pw -match '[^A-Za-z0-9]') 'password: all four kinds'
Assert-True ($sec.IsReadOnly()) 'password: read-only SecureString'
$sec2 = Get-MacModeRandomPassword
$bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec2)
try { $pw2 = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) } finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
Assert-True ($pw -cne $pw2) 'password: two are different'
$pw = $null; $pw2 = $null

# ---- optional: the real helper, read-only
if ($MacModeExe) {
    $tmp = Join-Path $env:TEMP ('wsm-macmode-test-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $tmp | Out-Null
    try {
        $cfg = Join-Path $tmp 'config.json'
        $out = Join-Path $tmp 'plan.txt'
        [IO.File]::WriteAllText($cfg, (ConvertTo-MacModeConfigJson -Account 'Mac' -WsmRoot 'C:\W' -BinDir 'C:\W\bin' -KeepServices @('Spooler')), [Text.UTF8Encoding]::new($false))
        $proc = Start-Process -FilePath $MacModeExe -ArgumentList @('services', 'plan', '--config', ('"' + $cfg + '"'), '--out', ('"' + $out + '"')) -Wait -PassThru -WindowStyle Hidden
        Assert-Equal 0 $proc.ExitCode 'wsm-macmode services plan: exit code'
        $text = ''
        if (Test-Path -LiteralPath $out) { $text = [IO.File]::ReadAllText($out) }
        Assert-True ($text -match 'Mac Mode services \(mode: disable\)') 'wsm-macmode services plan: report'
        Assert-True ($text -notmatch 'STOP\s+WinDefend') 'wsm-macmode services plan: never Defender'
        Assert-True ($text -notmatch 'STOP\s+Spooler\b') 'wsm-macmode services plan: -KeepServices honoured'
        Write-Host $text
    } finally { Remove-Item -LiteralPath $tmp -Recurse -Force }
}

# ---- optional: PSScriptAnalyzer (information only)
if (Get-Module -ListAvailable -Name PSScriptAnalyzer) {
    foreach ($f in @($installer, $common)) {
        $issues = @(Invoke-ScriptAnalyzer -Path $f -Severity Warning, Error)
        Write-Host "PSScriptAnalyzer $([IO.Path]::GetFileName($f)): $($issues.Count) warnings/errors"
        foreach ($i in $issues) { Write-Host "  $($i.Line): $($i.RuleName): $($i.Message)" }
    }
} else { Write-Host 'PSScriptAnalyzer is not installed: skipped (Install-Module PSScriptAnalyzer -Scope CurrentUser to run it).' }

Write-Host ''
if ($script:failed) { Write-Host "MAC MODE PS TESTS FAILED: $script:failed failed, $script:passed passed" -ForegroundColor Red; exit 1 }
Write-Host "MAC MODE PS TESTS PASSED ($script:passed checks)" -ForegroundColor Green
exit 0
