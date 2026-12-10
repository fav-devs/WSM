<#
.SYNOPSIS
  Pure helpers of Install-MacMode.ps1 (docs/mac-mode.md, section C). Dot-source it.

.DESCRIPTION
  Nothing in this file touches the machine: every function takes plain values and returns plain values, so
  tests/mac-mode/Test-MacMode.ps1 can check them without administrator rights, Pester or a Mac account.
  Windows PowerShell 5.1 and PowerShell 7 both work (no ternaries, no ?? and no -AsHashtable).
#>
Set-StrictMode -Version 2.0

$script:MacModeManifestVersion = 1

# Names Windows reserves, or that are already built-in accounts: never created, never adopted.
$script:MacModeReservedNames = @('Administrator', 'Guest', 'DefaultAccount', 'WDAGUtilityAccount', 'SYSTEM', 'LocalService',
    'NetworkService', 'Users', 'Administrators', 'Everyone', 'INTERACTIVE', 'krbtgt')

# Extensions of files the normal account may run later. The Mac account must not be able to plant or change them
# (they would then run as the administrator): Get-MacModeAclPlan denies it write on every folder that holds one.
$script:MacModeCodeExtensions = @('.exe', '.dll', '.sys', '.com', '.scr', '.cpl', '.ocx', '.msi', '.ps1', '.psm1', '.psd1',
    '.bat', '.cmd', '.vbs', '.wsf', '.py', '.pyw')

function Test-MacModeAccountName {
    <# True when Name can be a new local account: 1..20 characters, no characters Windows refuses, not reserved. #>
    [OutputType([bool])]
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Name)
    if ($Name.Length -lt 1 -or $Name.Length -gt 20) { return $false }
    if ($Name -match '["/\\\[\]:;|=,+*?<>@%]') { return $false }
    if ($Name -match '^[\s.]+$' -or $Name -match '[\x00-\x1f]') { return $false }
    if ($Name.EndsWith('.')) { return $false }
    foreach ($r in $script:MacModeReservedNames) { if ($Name -ieq $r) { return $false } }
    return $true
}

function Test-MacModeServicePattern {
    <# The same rule as wsm::macmode::valid_pattern (mac_mode.hpp): letters, digits, _ - . and the wildcards * ?,
       with at least one character that is not a wildcard. #>
    [OutputType([bool])]
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Pattern)
    if ($Pattern.Length -lt 1 -or $Pattern.Length -gt 256) { return $false }
    if ($Pattern -notmatch '^[A-Za-z0-9_.\-*?]+$') { return $false }
    return ($Pattern -match '[^*?]')
}

function ConvertTo-MacModeList {
    <# Accepts "a,b" strings and arrays (both, mixed); trims, drops empties, removes duplicates (case-insensitive),
       keeps the first spelling and the order. #>
    [OutputType([string[]])]
    param([AllowNull()][object[]]$Value)
    $out = [System.Collections.Generic.List[string]]::new()
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($v in @($Value)) {
        if ($null -eq $v) { continue }
        foreach ($part in ([string]$v -split ',')) {
            $t = $part.Trim()
            if ($t.Length -gt 0 -and $seen.Add($t)) { $out.Add($t) }
        }
    }
    return , $out.ToArray()
}

function Get-MacModeRamPlan {
    <# The VM memory of Mac Mode for -RamGiB on a PC with HostMiB of RAM. Mirrors wsm::macmode::limits: at most all
       but 4 GiB of the PC's RAM, never less than the ordinary limit (half the RAM), at least 4 GiB. wsmd applies the
       same limit again, so this only decides what the plan says. 0 = keep the normal size. #>
    param([Parameter(Mandatory)][int]$RamGiB, [Parameter(Mandatory)][long]$HostMiB)
    if ($RamGiB -le 0) { return [pscustomobject]@{ MiB = 0; Note = 'normal size (the VM keeps its own memory setting)' } }
    $want = [long]$RamGiB * 1024
    $half = [long][Math]::Floor($HostMiB / 2 / 256) * 256
    $big = [long]0
    if ($HostMiB -gt 4096) { $big = [long][Math]::Floor(($HostMiB - 4096) / 256) * 256 }
    $min = 4096
    $max = [Math]::Max([Math]::Max($big, $half), $min)
    $mib = [Math]::Min([Math]::Max($want, $min), $max)
    $note = "$([Math]::Round($mib / 1024, 1)) GiB of $([Math]::Round($HostMiB / 1024, 1)) GiB"
    if ($mib -ne $want) { $note += " (asked $RamGiB GiB; limited to 4 GiB .. all but 4 GiB of this PC)" }
    return [pscustomobject]@{ MiB = [int]$mib; Note = $note }
}

function ConvertTo-MacModeConfigJson {
    <# %ProgramData%\WSM\MacMode\config.json, read by wsm-macmode.exe and wsmd (wsm::macmode::parse_config). #>
    [OutputType([string])]
    param(
        [Parameter(Mandatory)][string]$Account,
        [Parameter(Mandatory)][string]$WsmRoot,
        [Parameter(Mandatory)][string]$BinDir,
        [ValidateSet('disable', 'stop')][string]$ServiceMode = 'disable',
        [bool]$UseDefaultServices = $true,
        [string[]]$StopServices = @(),
        [string[]]$KeepServices = @(),
        [int]$MemoryMiB = 0,
        [int]$Cpus = 0,
        [int]$ShutdownTimeoutS = 180,
        [ValidateSet('fit', 'fill', 'integer', 'native')][string]$Scale = 'fit',
        [ValidateSet('exclusive', 'borderless')][string]$Presenter = 'exclusive'
    )
    $cfg = [ordered]@{
        version            = 1
        account            = $Account
        wsm_root           = $WsmRoot
        bin_dir            = $BinDir
        services           = [ordered]@{
            mode     = $ServiceMode
            defaults = $UseDefaultServices
            stop     = @($StopServices)
            keep     = @($KeepServices)
        }
        memory_mib         = $MemoryMiB
        cpus               = $Cpus
        shutdown_timeout_s = $ShutdownTimeoutS
        scale              = $Scale
        presenter          = $Presenter
    }
    return ($cfg | ConvertTo-Json -Depth 5)
}

function ConvertTo-MacModeXmlText {
    [OutputType([string])]
    param([AllowEmptyString()][string]$Text)
    return [Security.SecurityElement]::Escape($Text)
}

function ConvertTo-MacModeTaskXml {
    <# Task Scheduler XML of the two SYSTEM tasks. Trim: at the logon of LogonUser. Restore: at boot and at any sign-out
       (Winlogon event 7002 in the System log); wsm-macmode waits until the Mac account is signed out before it restores. #>
    [OutputType([string])]
    param(
        [Parameter(Mandatory)][ValidateSet('Trim', 'Restore')][string]$Kind,
        [Parameter(Mandatory)][string]$ExePath,
        [Parameter(Mandatory)][string]$LogonUser
    )
    $exe = ConvertTo-MacModeXmlText ('"' + $ExePath + '"')
    if ($Kind -eq 'Trim') {
        $desc = 'WSM Mac Mode: stops optional services while the Mac account is signed in (states saved; restored at sign-out). docs/mac-mode.md'
        $triggers = "    <LogonTrigger>`r`n      <Enabled>true</Enabled>`r`n      <UserId>$(ConvertTo-MacModeXmlText $LogonUser)</UserId>`r`n    </LogonTrigger>"
        $taskArgs = 'services trim'
    } else {
        $desc = 'WSM Mac Mode: puts back the services Mac Mode stopped, once the Mac account is signed out. docs/mac-mode.md'
        $query = "<QueryList><Query Id=""0"" Path=""System""><Select Path=""System"">*[System[Provider[@Name='Microsoft-Windows-Winlogon'] and EventID=7002]]</Select></Query></QueryList>"
        $triggers = "    <BootTrigger>`r`n      <Enabled>true</Enabled>`r`n    </BootTrigger>`r`n" +
            "    <EventTrigger>`r`n      <Enabled>true</Enabled>`r`n      <Subscription>$(ConvertTo-MacModeXmlText $query)</Subscription>`r`n    </EventTrigger>"
        $taskArgs = 'services restore --wait-signed-out 120'
    }
    return @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Author>WSM</Author>
    <Description>$(ConvertTo-MacModeXmlText $desc)</Description>
  </RegistrationInfo>
  <Triggers>
$triggers
  </Triggers>
  <Principals>
    <Principal id="Author">
      <UserId>S-1-5-18</UserId>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>Queue</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>true</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings>
      <StopOnIdleEnd>false</StopOnIdleEnd>
      <RestartOnIdle>false</RestartOnIdle>
    </IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <ExecutionTimeLimit>PT10M</ExecutionTimeLimit>
    <Priority>5</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>$exe</Command>
      <Arguments>$taskArgs</Arguments>
    </Exec>
  </Actions>
</Task>
"@
}

function Get-MacModeTaskSddl {
    <# Security of the two tasks: SYSTEM and Administrators full control; the Mac account may read and run them (the
       shell runs "restore" before it signs out), not change or delete them. #>
    [OutputType([string])]
    param([Parameter(Mandatory)][ValidatePattern('^S-1-5-21-\d+-\d+-\d+-\d+$')][string]$Sid)
    return "D:(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;$Sid)"
}

function Test-MacModeCodeFile {
    [OutputType([bool])]
    param([Parameter(Mandatory)][string]$Name)
    $ext = [IO.Path]::GetExtension($Name)
    foreach ($e in $script:MacModeCodeExtensions) { if ($ext -ieq $e) { return $true } }
    return $false
}

function Get-MacModeNormalPath {
    [OutputType([string])]
    param([Parameter(Mandatory)][string]$Path)
    $p = $Path.Replace('/', '\')
    while ($p.Length -gt 3 -and $p.EndsWith('\')) { $p = $p.Substring(0, $p.Length - 1) }
    return $p
}

function Test-MacModePathUnder {
    <# True when Path is Parent or inside it (case-insensitive, no file system access). #>
    [OutputType([bool])]
    param([Parameter(Mandatory)][string]$Path, [Parameter(Mandatory)][string]$Parent)
    $p = Get-MacModeNormalPath $Path
    $r = Get-MacModeNormalPath $Parent
    if ($p -ieq $r) { return $true }
    $prefix = $r
    if (-not $prefix.EndsWith('\')) { $prefix += '\' }
    return $p.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)
}

function Get-MacModeAncestors {
    <# The folders from Root down to Dir's parent (Root included, Dir excluded). Empty when Dir is not under Root. #>
    [OutputType([string[]])]
    param([Parameter(Mandatory)][string]$Root, [Parameter(Mandatory)][string]$Dir)
    $r = Get-MacModeNormalPath $Root
    $d = Get-MacModeNormalPath $Dir
    if ($d -ieq $r -or -not (Test-MacModePathUnder -Path $d -Parent $r)) { return , @() }
    $rest = $d.Substring($r.Length).TrimStart('\').Split('\')
    $out = [System.Collections.Generic.List[string]]::new()
    $cur = $r
    $out.Add($cur)
    for ($i = 0; $i -lt $rest.Length - 1; $i++) {
        $cur = $cur.TrimEnd('\') + '\' + $rest[$i]
        $out.Add($cur)
    }
    return , $out.ToArray()
}

function Get-MacModeAclPlan {
    <# What the Mac account may do in WSM's folders, as icacls entries (Path, Action, Rights), for account Sid.
         Grant     Modify, inherited, on the WSM root and on each storage folder (D:\WSM\vms...) its junctions point to.
         DenyTree  no writing, deleting or ACL changes, inherited, on each folder holding programs or scripts
                   (CodeDirs), unless WSM must write inside it (DataDirs): the Mac account cannot plant or change a file
                   the normal account runs later.
         DenyDir   a code folder WSM writes inside: no new files in the folder itself (no DLL next to the program),
                   no deleting or renaming it, no ACL changes; its code files get DenyFile.
         DenyFile  no writing, deleting or ACL changes on one code file.
         DenyThis  the folders above a code folder, up to the root: not renamed or deleted (a renamed "bin" could be
                   replaced by one of the Mac account's), no ACL changes. Not inherited: what is inside stays writable.
       Pure: CodeFiles is the list of code files found (full paths) and CodeDirs whole folders treated as code (a .git
       folder: its hooks run when the normal account uses git); the installer collects both. #>
    param(
        [Parameter(Mandatory)][string]$WsmRoot,
        [Parameter(Mandatory)][ValidatePattern('^S-1-5-21-\d+-\d+-\d+-\d+$')][string]$Sid,
        [string[]]$StorageTargets = @(),
        [string[]]$CodeFiles = @(),
        [string[]]$CodeDirs = @(),
        [string[]]$DataDirs = @()
    )
    $root = Get-MacModeNormalPath $WsmRoot
    $acct = '*' + $Sid
    $rows = [System.Collections.Generic.List[object]]::new()
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    function Add-Row([string]$Path, [string]$Action, [string]$Rights) {
        if ($seen.Add($Action + '|' + $Path)) {
            $rows.Add([pscustomobject]@{ Path = $Path; Action = $Action; Rights = $Rights; Account = $acct })
        }
    }
    Add-Row $root 'Grant' '(OI)(CI)M'
    foreach ($t in @($StorageTargets)) { if ($t) { Add-Row (Get-MacModeNormalPath $t) 'Grant' '(OI)(CI)M' } }

    $dirs = [System.Collections.Generic.SortedDictionary[string, System.Collections.Generic.List[string]]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($f in @($CodeFiles)) {
        if (-not $f) { continue }
        $fp = Get-MacModeNormalPath $f
        if (-not (Test-MacModePathUnder -Path $fp -Parent $root)) { continue }
        $d = [IO.Path]::GetDirectoryName($fp)
        if (-not $dirs.ContainsKey($d)) { $dirs[$d] = [System.Collections.Generic.List[string]]::new() }
        $dirs[$d].Add($fp)
    }
    foreach ($cd in @($CodeDirs)) {
        if (-not $cd) { continue }
        $cdp = Get-MacModeNormalPath $cd
        if ((Test-MacModePathUnder -Path $cdp -Parent $root) -and -not $dirs.ContainsKey($cdp)) {
            $dirs[$cdp] = [System.Collections.Generic.List[string]]::new()
        }
    }
    foreach ($d in $dirs.Keys) {
        $mixed = ($d -ieq $root)
        foreach ($data in @($DataDirs)) { if ($data -and (Test-MacModePathUnder -Path $data -Parent $d)) { $mixed = $true } }
        foreach ($a in (Get-MacModeAncestors -Root $root -Dir $d)) { Add-Row $a 'DenyThis' '(D,DC,WDAC,WO)' }
        if ($mixed) {
            Add-Row $d 'DenyDir' '(WD,D,DC,WDAC,WO)'
            foreach ($f in $dirs[$d]) { Add-Row $f 'DenyFile' '(WD,AD,WEA,WA,D,WDAC,WO)' }
        } else {
            Add-Row $d 'DenyTree' '(OI)(CI)(WD,AD,WEA,WA,D,DC,WDAC,WO)'
        }
    }
    # A folder that is both an ancestor (DenyThis) and a code folder keeps only the stronger entry.
    $strong = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($r in $rows) { if ($r.Action -eq 'DenyTree' -or $r.Action -eq 'DenyDir') { [void]$strong.Add($r.Path) } }
    $final = @($rows | Where-Object { -not ($_.Action -eq 'DenyThis' -and $strong.Contains($_.Path)) })
    return , $final
}

function ConvertTo-MacModeIcaclsArgs {
    <# icacls.exe arguments for one row of Get-MacModeAclPlan (Remove = the undo of that row). #>
    [OutputType([string[]])]
    param([Parameter(Mandatory)][object]$Row, [switch]$Remove)
    if ($Remove) {
        if ($Row.Action -eq 'Grant') { return , @($Row.Path, '/remove:g', $Row.Account) }
        return , @($Row.Path, '/remove:d', $Row.Account)
    }
    if ($Row.Action -eq 'Grant') { return , @($Row.Path, '/grant', ($Row.Account + ':' + $Row.Rights)) }
    return , @($Row.Path, '/deny', ($Row.Account + ':' + $Row.Rights))
}

function ConvertTo-MacModeManifestJson {
    <# What the installer did, so -Uninstall undoes exactly that (%ProgramData%\WSM\MacMode\install.json). #>
    [OutputType([string])]
    param([Parameter(Mandatory)][hashtable]$Manifest)
    $m = [ordered]@{ version = $script:MacModeManifestVersion }
    foreach ($k in ($Manifest.Keys | Sort-Object)) { if ($k -ne 'version') { $m[$k] = $Manifest[$k] } }
    return ($m | ConvertTo-Json -Depth 6)
}

function ConvertFrom-MacModeManifestJson {
    <# The manifest as a hashtable; throws on anything else (the uninstaller then stops instead of guessing). #>
    [OutputType([hashtable])]
    param([Parameter(Mandatory)][AllowEmptyString()][string]$Json)
    if ([string]::IsNullOrWhiteSpace($Json)) { throw 'The Mac Mode manifest is empty.' }
    $o = $Json | ConvertFrom-Json
    if ($null -eq $o -or $o -isnot [pscustomobject]) { throw 'The Mac Mode manifest is not a JSON object.' }
    if ($o.PSObject.Properties.Name -notcontains 'version' -or [int]$o.version -ne $script:MacModeManifestVersion) {
        throw 'The Mac Mode manifest has an unknown version.'
    }
    $h = @{}
    foreach ($p in $o.PSObject.Properties) { $h[$p.Name] = $p.Value }
    return $h
}

function Get-MacModeRandomPassword {
    <# A random password for the Mac account: Length characters from upper, lower, digits and symbols, at least one of
       each, from the system's cryptographic generator. Returned as a SecureString (never as plain text). #>
    [OutputType([Security.SecureString])]
    param([ValidateRange(16, 127)][int]$Length = 24)
    $sets = @('ABCDEFGHJKLMNPQRSTUVWXYZ', 'abcdefghijkmnopqrstuvwxyz', '23456789', '!#$%()*+-.:=?@[]^_{}~')
    $all = -join $sets
    $rng = [Security.Cryptography.RandomNumberGenerator]::Create()
    try {
        $pick = {
            param([string]$From)
            $b = [byte[]]::new(4)
            do { $rng.GetBytes($b); $n = [BitConverter]::ToUInt32($b, 0) } while ($n -ge ([uint32]::MaxValue - ([uint32]::MaxValue % [uint32]$From.Length)))
            return $From[[int]($n % [uint32]$From.Length)]
        }
        $chars = [System.Collections.Generic.List[char]]::new()
        foreach ($set in $sets) { $chars.Add((& $pick $set)) }
        while ($chars.Count -lt $Length) { $chars.Add((& $pick $all)) }
        # Shuffle (Fisher-Yates) so the first four are not always upper, lower, digit, symbol.
        for ($i = $chars.Count - 1; $i -gt 0; $i--) {
            $b = [byte[]]::new(4); $rng.GetBytes($b)
            $j = [int]([BitConverter]::ToUInt32($b, 0) % [uint32]($i + 1))
            $t = $chars[$i]; $chars[$i] = $chars[$j]; $chars[$j] = $t
        }
        $secure = [Security.SecureString]::new()
        foreach ($c in $chars) { $secure.AppendChar($c) }
        for ($i = 0; $i -lt $chars.Count; $i++) { $chars[$i] = [char]0 }
        $secure.MakeReadOnly()
        return $secure
    } finally { $rng.Dispose() }
}

function Get-MacModePlan {
    <# The plan printed before anything changes: one line per step, from facts the installer gathered (a hashtable).
       Keys: Mode (Install|Repair|Uninstall), Account, AccountExists, AccountOurs, AccountIsAdmin, PasswordMode
       (Random|Given|None|Keep), ProfileExists, WsmRoot, BinDir, MacModeExe, ProgramFilesDir, DataDir, StorageTargets,
       AclRows, RamNote, Cpus, ServiceMode, UseDefaults, StopServices, KeepServices, AutoLogin, AutoLoginOther,
       Defender, DefenderScript, KeepAccount, Presenter. Returns @{ Steps = string[]; Blockers = string[] }. #>
    param([Parameter(Mandatory)][hashtable]$Facts)
    function Get-Fact([string]$k, $default = $null) { if ($Facts.ContainsKey($k)) { return $Facts[$k] } return $default }
    $steps = [System.Collections.Generic.List[string]]::new()
    $block = [System.Collections.Generic.List[string]]::new()
    $acct = [string](Get-Fact 'Account' 'Mac')
    $mode = [string](Get-Fact 'Mode' 'Install')

    if (-not (Test-MacModeAccountName $acct)) { $block.Add("'$acct' cannot be a Windows account name (1-20 characters, no \ / [ ] : ; | = , + * ? < > @ "" %).") }

    if ($mode -eq 'Uninstall') {
        $steps.Add("Put back every service Mac Mode stopped (wsm-macmode services restore), if any are still stopped")
        $steps.Add("Remove the scheduled tasks \WSM\Mac Mode - trim services and \WSM\Mac Mode - restore services")
        $n = @(Get-Fact 'AclRows' @()).Count
        if ($n) { $steps.Add("Remove the $n permission entries of '$acct' on WSM's folders (listed in install.json)") }
        if (Get-Fact 'AutoLogin' $false) { $steps.Add('Turn automatic sign-in to the Mac account off (back to the values saved at install)') }
        if (Get-Fact 'Defender' $false) { $steps.Add("Offer to undo the Defender exclusions: $(Get-Fact 'DefenderScript' 'scripts\Set-MacModeDefender.ps1') -Action Uninstall") }
        $steps.Add("Delete $(Get-Fact 'ProgramFilesDir' '%ProgramFiles%\WSM\MacMode') and $(Get-Fact 'DataDir' '%ProgramData%\WSM\MacMode') (config, saved service states, logs)")
        if (Get-Fact 'KeepAccount' $false) {
            $steps.Add("Keep the account '$acct'; its shell goes back to Explorer (the Shell value Mac Mode set is removed from its registry)")
        } elseif (Get-Fact 'AccountOurs' $false) {
            $steps.Add("Delete the account '$acct' and its profile folder (only that account; created by this installer)")
        } elseif (Get-Fact 'AccountExists' $false) {
            $steps.Add("Keep the account '$acct' (this installer did not create it)")
        }
        $steps.Add('Your own account, its settings and the WSM install are not changed. The VM gets its normal memory at its next start outside Mac Mode.')
        return @{ Steps = $steps.ToArray(); Blockers = $block.ToArray() }
    }

    if (Get-Fact 'AccountExists' $false) {
        if (-not (Get-Fact 'AccountOurs' $false)) { $block.Add("An account named '$acct' already exists and was not created by this installer. Pick another -AccountName; existing accounts are never changed.") }
        elseif (Get-Fact 'AccountIsAdmin' $false) { $block.Add("'$acct' is an administrator now. Mac Mode needs a standard account: remove it from Administrators, or -Uninstall and install again.") }
        else { $steps.Add("Reuse the account '$acct' created earlier by this installer") }
    } else {
        switch ([string](Get-Fact 'PasswordMode' 'Random')) {
            'None' { $steps.Add("Create the local standard account '$acct' WITHOUT a password (you chose -NoPassword: anyone at this PC can sign in to it)") }
            'Given' { $steps.Add("Create the local standard account '$acct' with the password you gave") }
            default { $steps.Add("Create the local standard account '$acct' with a random 24-character password, saved encrypted for your account only (see it with -ShowPassword)") }
        }
        $steps.Add("Add '$acct' to the Users group only (not Administrators)")
    }
    if (-not (Get-Fact 'ProfileExists' $false)) { $steps.Add("Create the profile folder of '$acct' (CreateProfile; nobody signs in)") }
    $steps.Add("Set the Windows shell of '$acct' only (its own registry: HKCU\Software\Microsoft\Windows NT\CurrentVersion\Winlogon\Shell) to $(Get-Fact 'ProgramFilesDir' '%ProgramFiles%\WSM\MacMode')\wsm-macmode.exe. Other accounts keep Explorer.")
    $steps.Add("Copy wsm-macmode.exe from $(Get-Fact 'BinDir' '?') to $(Get-Fact 'ProgramFilesDir' '%ProgramFiles%\WSM\MacMode') (administrators only can change it)")
    $steps.Add("Write $(Get-Fact 'DataDir' '%ProgramData%\WSM\MacMode')\config.json (administrators: change; everyone else: read)")
    $svc = "services: mode $(Get-Fact 'ServiceMode' 'disable')"
    if (Get-Fact 'UseDefaults' $true) { $svc += ', the default list' } else { $svc += ', no default list' }
    $stop = @(Get-Fact 'StopServices' @()); $keep = @(Get-Fact 'KeepServices' @())
    if ($stop.Count) { $svc += ', also stop: ' + ($stop -join ', ') }
    if ($keep.Count) { $svc += ', keep: ' + ($keep -join ', ') }
    $steps.Add("  $svc")
    $steps.Add("  VM memory in Mac Mode: $(Get-Fact 'RamNote' 'normal size')" + $(if ([int](Get-Fact 'Cpus' 0) -gt 0) { ", $(Get-Fact 'Cpus') CPUs" } else { '' }))
    $steps.Add("  Mac display: $(Get-Fact 'Presenter' 'exclusive') full screen")
    $rows = @(Get-Fact 'AclRows' @())
    $grants = @($rows | Where-Object { $_.Action -eq 'Grant' })
    $denies = @($rows | Where-Object { $_.Action -ne 'Grant' })
    foreach ($g in $grants) { $steps.Add("Let '$acct' change files in $($g.Path)") }
    if ($denies.Count) { $steps.Add("Keep '$acct' from changing programs and scripts there: $($denies.Count) deny entries (folders with .exe/.dll/.ps1 files; listed in install.json)") }
    $steps.Add('Register two scheduled tasks that run as SYSTEM (the Mac account cannot stop services itself):')
    $steps.Add("  \WSM\Mac Mode - trim services     at the sign-in of '$acct': save the service states, then stop the listed services")
    $steps.Add("  \WSM\Mac Mode - restore services  at every sign-out and every boot: put the saved states back once '$acct' is signed out")
    if (Get-Fact 'AutoLogin' $false) {
        if (Get-Fact 'AutoLoginOther' $false) { $block.Add('Automatic sign-in is already set up for another account. Turn it off first (netplwiz or Sysinternals Autologon), then run this again.') }
        else { $steps.Add("Sign in to '$acct' automatically when Windows starts (HKLM Winlogon AutoAdminLogon; the password goes to the LSA secret store, never into the registry as text). Undone by -Uninstall.") }
    }
    if (Get-Fact 'Defender' $false) {
        if (Get-Fact 'DefenderScript' $null) { $steps.Add("Run $(Get-Fact 'DefenderScript') -Action Apply (Defender exclusions for the VM folder and QEMU/wsmd only; it asks before it changes anything)") }
        else { $block.Add('-DefenderExclusions needs scripts\Set-MacModeDefender.ps1 next to this script (another branch adds it). Leave the switch off, or update the scripts folder.') }
    }
    $steps.Add('Nothing else changes: your account, its startup apps, Explorer, other users and Defender stay as they are.')
    return @{ Steps = $steps.ToArray(); Blockers = $block.ToArray() }
}
