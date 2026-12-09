<#
Live test for wsmfs (Mac files in Explorer). Requires: the WSM VM running, `ssh wsm` configured, and
`wsmfs mount` running. Touches ONLY /Users/wsm/wsm-files-test on the guest (and <mount>\wsm-files-test here).
Usage: powershell -File scripts\test-mac-files-live.ps1 [-Mount $env:USERPROFILE\WSM-Mac] [-Big] [-Settle 8]
  -Big   also creates and hydrates a 1 GB file (slow; bounded by the VM's SSH speed)
#>
param([string]$Mount = "$env:USERPROFILE\WSM-Mac", [switch]$Big, [int]$Settle = 8)
$ErrorActionPreference = 'Stop'
$guest = '/Users/wsm/wsm-files-test'; $local = Join-Path $Mount 'wsm-files-test'
$script:fail = 0
function Check($name, [bool]$ok, $detail = '') { if ($ok) { "PASS  $name $detail" } else { "FAIL  $name $detail"; $script:fail++ } }
function Mac([string]$cmd) { (& ssh wsm $cmd) -join "`n" }

Check 'mount is up' (Test-Path $Mount)
Mac "mkdir -p $guest/sub && cd $guest && [ -f ten.bin ] || dd if=/dev/urandom of=ten.bin bs=1m count=10 2>/dev/null" | Out-Null
$e = "edit-$(Get-Random).txt"
Mac "echo 'hello from mac' > $guest/$e" | Out-Null
Mac "cd $guest/sub && [ -f f1000.txt ] || for i in `$(seq 1 1000); do echo `$i > f`$i.txt; done" | Out-Null
Start-Sleep ($Settle + 4)    # let Windows see what we just created on the Mac

# 1. browse
$t = Measure-Command { $n = (Get-ChildItem "$local\sub").Count }
Check 'list 1000 entries < 1 s' ($n -eq 1000 -and $t.TotalSeconds -lt 1) ("n=$n  {0:N0} ms" -f $t.TotalMilliseconds)
# 2. 10 MB hydrate + hash
$t = Measure-Command { $wh = (Get-FileHash "$local\ten.bin" -Algorithm SHA256).Hash }
$mh = (Mac "shasum -a 256 $guest/ten.bin").Split(' ')[0]
Check '10 MB file hash matches Mac' ($wh -ieq $mh) ("{0:N2} s" -f $t.TotalSeconds)
# 3. 1 GB
if ($Big) {
    Mac "cd $guest && [ -f one-gb.bin ] || dd if=/dev/urandom of=one-gb.bin bs=1m count=1024 2>/dev/null" | Out-Null
    Start-Sleep 10
    $t = Measure-Command { $wh = (Get-FileHash "$local\one-gb.bin" -Algorithm SHA256).Hash }
    $mh = (Mac "shasum -a 256 $guest/one-gb.bin").Split(' ')[0]
    Check '1 GB file hash matches Mac' ($wh -ieq $mh) ("{0:N0} s = {1:N1} MB/s incl. hashing" -f $t.TotalSeconds, (1024 / $t.TotalSeconds))
}
# 4. edit on Windows -> Mac
Get-Content "$local\$e" | Out-Null
$stamp = "edited-on-windows-" + (Get-Random)
Add-Content "$local\$e" $stamp
Start-Sleep $Settle
Check 'Windows edit reaches the Mac' ((Mac "cat $guest/$e") -match $stamp)
# 5. create / rename / delete from Windows
$d = "win-dir-" + (Get-Random)
New-Item -ItemType Directory "$local\$d" | Out-Null
'a' | Set-Content "$local\$d\a.txt"
"caf$([char]0xE9): a?b*c" | Set-Content "$local\$d\unicode-$([char]0xE9).txt"
Start-Sleep $Settle
Check 'create dir+file from Windows' ((Mac "ls $guest/$d") -match 'a.txt')
Rename-Item "$local\$d\a.txt" 'b.txt'
Start-Sleep 3
Check 'rename from Windows' ((Mac "ls $guest/$d") -match 'b.txt' -and -not ((Mac "ls $guest/$d") -match '^a.txt'))
Remove-Item "$local\$d\b.txt"
Start-Sleep 3
Check 'delete from Windows' (-not ((Mac "ls $guest/$d") -match 'b.txt'))
# 6. Mac-side changes appear on Windows
$m = "mac-made-" + (Get-Random)
Mac "echo mac > $guest/$m.txt; mkdir $guest/$m.dir" | Out-Null
Start-Sleep ($Settle + 4)
Check 'Mac-created file/dir appear' ((Test-Path "$local\$m.txt") -and (Test-Path "$local\$m.dir"))
Mac "mv $guest/$m.txt $guest/$m-renamed.txt" | Out-Null
Start-Sleep ($Settle + 4)
Check 'Mac rename appears' ((Test-Path "$local\$m-renamed.txt") -and -not (Test-Path "$local\$m.txt"))
Mac "rm -f $guest/$m-renamed.txt; rmdir $guest/$m.dir" | Out-Null
Start-Sleep ($Settle + 4)
Check 'Mac delete appears' (-not (Test-Path "$local\$m-renamed.txt") -and -not (Test-Path "$local\$m.dir"))
# 7. conflict: both sides change the same file -> keep both, never overwrite the newer Mac file
$c = "conflict-$(Get-Random).txt"
Mac "echo base > $guest/$c" | Out-Null
Start-Sleep ($Settle + 4)
Get-Content "$local\$c" | Out-Null
Mac "sleep 1; echo mac-version > $guest/$c" | Out-Null          # remote changes after Windows hydrated it
Add-Content "$local\$c" 'windows-version'
Start-Sleep ($Settle + 6)
$macFiles = Mac "ls $guest | grep '^conflict-'"
Check 'conflict keeps both versions' ((Mac "cat $guest/$c") -match 'mac-version' -and $macFiles -match 'conflict WSM-Windows') $macFiles
# cleanup of what this script created
Mac "cd $guest && sh -c 'rm -rf win-dir-* mac-made-* conflict-* edit-*'" | Out-Null
"`n$script:fail failure(s)"; exit $script:fail
