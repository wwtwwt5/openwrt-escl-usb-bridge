# Open and close an empty connection to the print port: p910nd accepts, opens the
# printer device and finishes a 0-byte job. Nothing is sent, nothing is printed.
# usage: powershell -File tcp-9100-check.ps1 -Address <print server IP> [-HoldSeconds 5]
param([Parameter(Mandatory = $true)][string]$Address, [int]$HoldSeconds = 0)
$c = New-Object Net.Sockets.TcpClient
$c.Connect($Address, 9100)
Start-Sleep -Milliseconds (1000 * $HoldSeconds + 500)
"connected: " + $c.Connected
$c.Close()
