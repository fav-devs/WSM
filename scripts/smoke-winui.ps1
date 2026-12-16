# Smoke check of the WSM Manager (WinUI 3): it starts and stays up, and every page opens and draws.
#
#   pwsh scripts\smoke-winui.ps1                          # against the running wsmd (127.0.0.1:17421)
#   pwsh scripts\smoke-winui.ps1 -Mock ready              # against tools\mock-wsmd (needs Node.js; stop the real wsmd first)
#   pwsh scripts\smoke-winui.ps1 -Pages Mac,Mac/desktop    # only some pages (a page, a former page, or Page/section)
#   pwsh scripts\smoke-winui.ps1 -BinDir C:\path\to\bin -OutDir C:\temp\shots
#   pwsh scripts\smoke-winui.ps1 -Pages @() -States ready      # only one lifecycle state picture
#
# 1. Liveness: WsmManagerWinUI.exe starts and is still running after -AliveSeconds, then closes when asked.
# 2. Pages: for each page, WsmManagerWinUI.exe --page <name> --screenshot <OutDir>\<name>.png must exit 0 within
#    -PageTimeout seconds and leave a PNG. A crash leaves <name>.png.error.txt with the reason; a native crash
#    (0xC0000005) leaves none, so the table shows the last line of <name>.png.progress.txt instead, the step the app
#    was on ("make Mac/desktop", "navigate Mac"). A page that fails is then tried one section at a time
#    (--page Page/section --isolate, to isolate-Page-section.png; sections from NavMap.cs), so the table names the
#    section that fails. The default list is
#    the six pages (src/wsm-manager-winui/NavMap.cs) and a few former page names that must still land on their
#    section (Snapshots is the tray's link); "Page/section" names are saved as Page-section.png. "shown:" in the
#    table is what the app showed (<name>.png.page.txt: "Setup", "Mac", "Mac/snapshots").
#    --page Mac --screenshot is the check that caught pages missing from the XAML type information (every page but
#    Setup crashed in Frame.Navigate); keep the six pages in the default list.
# 3. Lifecycle states: for each -States name, the Apps page with --state <name> (the header chip and banner pinned to
#    that state, wsmd never started) to <OutDir>\state-<name>.png: service-down, service-starting, service-busy,
#    mac-off, mac-starting, ready, mac-attention.
# The PNGs are for a page-by-page look against docs/webview-removal-parity.md. Exit code: 0 all passed, 1 otherwise.
# The app is started directly (not through WsmManager.exe) so a Manager already open doesn't swallow the run.
param(
    [string]$BinDir = "",
    [string]$OutDir = "",
    [string[]]$Pages = @('Setup', 'Apps', 'Mac', 'Resources', 'FilesNetwork', 'DevicesNotifications', 'Settings',
                         'Library', 'Snapshots', 'Network', 'MacSettings', 'Apps/developer', 'Resources/storage'),
    [string[]]$States = @('service-down', 'service-starting', 'service-busy', 'mac-off', 'mac-starting', 'ready', 'mac-attention'),
    [string]$Mock = "",
    [int]$AliveSeconds = 10,
    [int]$PageTimeout = 60
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $BinDir) { $BinDir = Join-Path $root 'build\native\bin' }
if (-not $OutDir) { $OutDir = Join-Path $root 'build\smoke-winui' }
$exe = Join-Path $BinDir 'winui\WsmManagerWinUI.exe'
if (-not (Test-Path $exe)) { throw "missing $exe - build it first: pwsh scripts\build-manager-winui.ps1 -BinDir $BinDir" }
if (-not (Test-Path (Join-Path $BinDir 'wsm_manager_bridge.dll'))) { Write-Warning 'wsm_manager_bridge.dll is missing: the password rows stay hidden.' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

function Test-Daemon {
    try { $c = [Net.Sockets.TcpClient]::new(); $c.Connect('127.0.0.1', 17421); $c.Close(); return $true } catch { return $false }
}

$mockProc = $null
if ($Mock) {
    if (Test-Daemon) { throw 'Port 17421 is in use (wsmd is running?). Quit WSM from the tray first, then run with -Mock.' }
    $node = Get-Command node -ErrorAction SilentlyContinue
    if (-not $node) { throw '-Mock needs Node.js (node on PATH).' }
    # The Manager starts wsmd itself when nothing answers: not while the mock stands in for it.
    $env:WSM_NO_SERVICE_AUTOSTART = '1'
    $mockProc = Start-Process $node.Source -ArgumentList @((Join-Path $root 'tools\mock-wsmd\server.mjs'), '17421') -PassThru -WindowStyle Hidden
    for ($i = 0; $i -lt 50 -and -not (Test-Daemon); $i++) { Start-Sleep -Milliseconds 100 }
    Invoke-WebRequest -UseBasicParsing "http://127.0.0.1:17421/mock?scenario=$([Uri]::EscapeDataString($Mock))" | Out-Null
    Write-Host "Mock wsmd running, scenario '$Mock'"
} elseif (-not (Test-Daemon)) {
    throw 'wsmd is not running on 127.0.0.1:17421. Start WSM (WsmManager.exe starts it) or use -Mock <scenario>.'
}

# Each page's sections, as NavMap.cs lists them: Moved ("OldTag", "Old title", "Tag", "section") and Added
# ("Tag", "section", "Label").
$navMap = Get-Content -Raw (Join-Path $root 'src\wsm-manager-winui\NavMap.cs')
$sections = @([regex]::Matches($navMap, '\("(\w+)", "[^"]+", "(\w+)", "([a-z]+)"\)') | ForEach-Object { [pscustomobject]@{ OldTag = $_.Groups[1].Value; Tag = $_.Groups[2].Value; Section = $_.Groups[3].Value } }) +
            @([regex]::Matches($navMap, '\("(\w+)", "([a-z]+)", "[^"]+"\)') | ForEach-Object { [pscustomobject]@{ OldTag = $null; Tag = $_.Groups[1].Value; Section = $_.Groups[2].Value } })

# One run of the app on one page: --page <page> --screenshot <OutDir>\<file> [--state <state>] [extra].
# Ok, Detail for the table, and Tag: the page the app went to (from its "navigate <Tag> (...)" step).
function Invoke-Shot($page, $file, $state, $extra) {
    $png = Join-Path $OutDir $file
    Remove-Item -Force -ErrorAction SilentlyContinue $png, "$png.error.txt", "$png.page.txt", "$png.progress.txt"
    $appArgs = @("--page", "`"$page`"", "--screenshot", "`"$png`"") + $extra
    if ($state) { $appArgs += @("--state", $state) }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $pp = Start-Process $exe -ArgumentList $appArgs -WorkingDirectory (Split-Path $exe) -PassThru
    $steps = @()
    $timedOut = -not $pp.WaitForExit($PageTimeout * 1000)
    if ($timedOut) { $pp.Kill() }
    if (Test-Path "$png.progress.txt") { $steps = @(Get-Content "$png.progress.txt" | Where-Object { $_ } | ForEach-Object { $_ -replace '^\S+ ', '' }) }
    $tag = $steps | ForEach-Object { if ($_ -match '^navigate (\w+) \(') { $Matches[1] } } | Select-Object -Last 1
    $last = if ($steps) { "; last step: " + $steps[-1] } else { '; no steps recorded' }
    if ($timedOut) { return [pscustomobject]@{ Ok = $false; Tag = $tag; Detail = "no picture within ${PageTimeout}s$last" } }
    $code = $pp.ExitCode
    $hex = '0x{0:X8}' -f $code
    $shown = if (Test-Path "$png.page.txt") { (Get-Content -Raw "$png.page.txt").Trim() } else { '' }
    $ok = $code -eq 0 -and (Test-Path $png) -and (Get-Item $png).Length -gt 2000
    $detail = if ($ok) { "{0:N1}s, {1:N0} KB, shown: {2}" -f $sw.Elapsed.TotalSeconds, ((Get-Item $png).Length / 1KB), $shown }
              elseif (Test-Path "$png.error.txt") { "exit $code`: " + ((Get-Content -Raw "$png.error.txt") -split "`n")[0] + $last }
              elseif ($code -eq -1073741819) { "exit $hex (access violation, a native crash)$last" }
              else { "exit $hex, no picture$last" }
    # Setup opens only when asked for; any other page falls back to the wizard while macOS isn't set up.
    if ($ok -and $page -ne 'Setup' -and $shown -eq 'Setup') { $detail += ' (macOS not set up: the wizard was shown)' }
    return [pscustomobject]@{ Ok = $ok; Tag = $tag; Detail = $detail }
}

$results = New-Object System.Collections.Generic.List[object]
function Add-Result($name, $ok, $detail) {
    $results.Add([pscustomobject]@{ Check = $name; Result = $(if ($ok) { 'PASS' } else { 'FAIL' }); Detail = $detail })
}

try {
    # 1. Liveness.
    $p = Start-Process $exe -WorkingDirectory (Split-Path $exe) -PassThru
    Start-Sleep -Seconds $AliveSeconds
    if ($p.HasExited) {
        Add-Result 'starts and stays up' $false ("exited after <{0}s with code 0x{1:X8}" -f $AliveSeconds, $p.ExitCode)
    } else {
        $p.Refresh()
        $titled = $p.MainWindowHandle -ne [IntPtr]::Zero
        [void]$p.CloseMainWindow()
        $closed = $p.WaitForExit(10000)
        if (-not $closed) { $p.Kill() }
        Add-Result 'starts and stays up' $titled $(if ($titled) { "window up for ${AliveSeconds}s, closed: $closed" } else { 'running but no main window' })
    }

    # 2. Each page, then 3. each lifecycle state (on the Apps page).
    $shots = @($Pages | ForEach-Object { [pscustomobject]@{ Name = "page $_"; Page = $_; File = (($_ -replace '[\\/:*?"<>| &]', '-') + '.png'); State = $null } }) +
             @($States | ForEach-Object { [pscustomobject]@{ Name = "state $_"; Page = 'Apps'; File = "state-$_.png"; State = $_ } })
    $failedPages = New-Object System.Collections.Generic.List[object]
    foreach ($shot in $shots) {
        $r = Invoke-Shot $shot.Page $shot.File $shot.State @()
        Add-Result $shot.Name $r.Ok $r.Detail
        if (-not $r.Ok -and -not $shot.State -and $shot.Page -ne 'Setup') { $failedPages.Add([pscustomobject]@{ Page = $shot.Page; Tag = $r.Tag }) }
    }

    # 4. A page that failed: each of its sections alone, so the one that fails is named.
    $tried = @{}
    foreach ($f in $failedPages) {
        # The page the app went to; if it crashed before that, the name asked for (a page, or a former page's tag).
        $tag = if ($f.Tag) { $f.Tag } else { ($f.Page -split '/')[0] }
        $old = $sections | Where-Object { $_.OldTag -eq $tag -and -not ($sections | Where-Object Tag -eq $tag) } | Select-Object -First 1
        if ($old) { $tag = $old.Tag }
        # Every section of the page, not only one asked for: the crash may be in a neighbour on the same page.
        $want = @($sections | Where-Object Tag -eq $tag | ForEach-Object Section)
        if (-not $want) { Add-Result "isolate $($f.Page)" $false "no sections known for page '$tag' (NavMap.cs)"; continue }
        foreach ($sec in $want) {
            if ($tried["$tag/$sec"]) { continue }
            $tried["$tag/$sec"] = $true
            $r = Invoke-Shot "$tag/$sec" "isolate-$tag-$sec.png" $null @('--isolate')
            Add-Result "isolate $tag/$sec" $r.Ok $r.Detail
        }
    }
} finally {
    if ($mockProc -and -not $mockProc.HasExited) { $mockProc.Kill() }
}

$results | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
Write-Host "Pictures: $OutDir"
if ($results | Where-Object Result -eq 'FAIL') { exit 1 }
exit 0
