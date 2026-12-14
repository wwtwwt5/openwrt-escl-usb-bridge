# Show the Windows queue, port, defaults and driver properties of the printer behind <Address>.
# usage: powershell -File printer-info.ps1 -Address <print server IP>
param([Parameter(Mandatory = $true)][string]$Address)
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$p = (Get-Printer | Where-Object { $_.PortName -eq $Address -or $_.PortName -like "*$Address" } | Select-Object -First 1).Name
"== port"
Get-PrinterPort -Name (Get-Printer -Name $p).PortName | Format-List Name, PrinterHostAddress, PortNumber, Protocol, SNMPEnabled | Out-String -Width 200
"== print configuration (defaults for this user)"
Get-PrintConfiguration -PrinterName $p | Format-List PaperSize, DuplexingMode, Color, Collate | Out-String -Width 200
"== driver properties"
Get-PrinterProperty -PrinterName $p | Format-Table PropertyName, Value -AutoSize | Out-String -Width 220
"== region"
"Culture: " + (Get-Culture).Name + "   HomeLocation GeoId: " + (Get-WinHomeLocation).GeoId + " " + (Get-WinHomeLocation).HomeLocation
