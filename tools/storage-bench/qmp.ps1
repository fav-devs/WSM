param([string]$CmdFile="",[string]$Sock,[string[]]$Cmds,[int]$TimeoutMs=8000)
if($Cmds.Count -eq 1 -and $Cmds[0] -notmatch "^{"){$Cmds=$Cmds[0] -split ","}
if($CmdFile){$Cmds=Get-Content $CmdFile}
$s=New-Object System.Net.Sockets.Socket([System.Net.Sockets.AddressFamily]::Unix,[System.Net.Sockets.SocketType]::Stream,[System.Net.Sockets.ProtocolType]::Unspecified)
$s.ReceiveTimeout=$TimeoutMs; $s.SendTimeout=$TimeoutMs
$s.Connect((New-Object System.Net.Sockets.UnixDomainSocketEndPoint($Sock)))
$ns=New-Object System.Net.Sockets.NetworkStream($s)
$r=New-Object IO.StreamReader($ns); $w=New-Object IO.StreamWriter($ns); $w.AutoFlush=$true
$null=$r.ReadLine()
function Call($c){ $w.WriteLine($c); while($true){ $l=$r.ReadLine(); if($l -match '"return"|"error"'){return $l} } }
$null=Call '{"execute":"qmp_capabilities"}'
foreach($c in $Cmds){ if($c -notmatch '^\{'){ $c='{"execute":"'+$c+'"}' }; Call $c }
$s.Close()
