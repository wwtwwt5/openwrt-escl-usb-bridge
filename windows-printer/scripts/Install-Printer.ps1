[CmdletBinding()]
param(
    # IPv4 address of the print server (the router running p910nd on TCP 9100)
    [Parameter(Mandatory = $true)][string]$Address,
    [string]$PrinterName = 'HP LaserJet MFP M427fdw',
    # Folder holding the extracted HP driver package (see README); only needed if the driver is not installed yet
    [string]$DriverDir = (Join-Path (Split-Path $PSScriptRoot -Parent) 'driver'),
    [switch]$CheckOnly,
    [switch]$TestDuplex
)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$driverName = 'HP LaserJet Pro MFP M426f-M427f PCL 6'
$root = Split-Path $PSScriptRoot -Parent
$parsedAddress = $null
if (-not [Net.IPAddress]::TryParse($Address, [ref]$parsedAddress) -or $parsedAddress.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetwork) { throw 'Address must be an IPv4 address.' }
if ($PrinterName -match '[\\/\r\n]' -or [string]::IsNullOrWhiteSpace($PrinterName)) { throw 'Invalid printer name.' }
if ($env:PROCESSOR_ARCHITECTURE -ne 'AMD64' -or -not [Environment]::Is64BitProcess) { throw 'Run with 64-bit Windows PowerShell on an x64 Windows PC. ARM64 is not supported by this bundled driver.' }
Import-Module PrintManagement -ErrorAction Stop

function Test-AutomaticDuplex([string]$CapabilitiesXml) {
    [xml]$xml = $CapabilitiesXml
    $ns = New-Object Xml.XmlNamespaceManager($xml.NameTable)
    $ns.AddNamespace('psf', 'http://schemas.microsoft.com/windows/2003/08/printing/printschemaframework')
    foreach ($option in @('psk:TwoSidedLongEdge', 'psk:TwoSidedShortEdge')) {
        $node = $xml.SelectSingleNode("//psf:Feature[@name='psk:DocumentDuplex']/psf:Option[@name='$option']/psf:ScoredProperty[@name='psk:DuplexMode']/psf:Value", $ns)
        if ($null -eq $node -or $node.InnerText -ne 'psk:Automatic') { return $false }
    }
    return $true
}
# The HP driver is not redistributed with this script. If its files are present in
# $DriverDir, verify every one against driver-manifest.json using .NET (no external
# hash utility needed), so only the exact HP package this was tested with is installed.
$driverInstalled = [bool](Get-PrinterDriver -Name $driverName -ErrorAction SilentlyContinue)
$driverFiles = Test-Path -LiteralPath (Join-Path $DriverDir 'hpma5a2a_x64.inf')
if ($driverFiles) {
    $manifest = Get-Content -LiteralPath (Join-Path $root 'driver-manifest.json') -Raw | ConvertFrom-Json
    foreach ($entry in $manifest) {
        $path = Join-Path $DriverDir $entry.path
        if (-not (Test-Path -LiteralPath $path)) { throw "Driver file missing: $path. Extract the complete HP package into $DriverDir." }
        $stream = [IO.File]::OpenRead($path)
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $hash = ([BitConverter]::ToString($sha.ComputeHash($stream))).Replace('-', '').ToLowerInvariant() }
        finally { $sha.Dispose(); $stream.Dispose() }
        if ($hash -ne $entry.sha256) { throw "Driver file hash mismatch: $($entry.path). This script expects HP package 19133_904-606_1_2 (see README)." }
    }
    Write-Output "Driver files in ${DriverDir}: OK ($(@($manifest).Count) files verified)"
} elseif ($driverInstalled) {
    Write-Output "Driver already installed: $driverName"
} else {
    Write-Output "Driver not installed and no driver files in $DriverDir"
    if (-not $CheckOnly) { throw "Download and extract the HP driver package into $DriverDir first (see README), or pass -DriverDir." }
}
$client = New-Object Net.Sockets.TcpClient
try {
    $task = $client.ConnectAsync($Address, 9100)
    if (-not $task.Wait(4000) -or -not $client.Connected) { throw 'TCP connection timed out.' }
    Write-Output "Print server reachable: ${Address}:9100"
} catch { throw "Cannot reach ${Address}:9100. Check router p910nd bind address and USB cable. Details: $_" }
finally { $client.Dispose() }
$existing = Get-Printer -Name $PrinterName -ErrorAction SilentlyContinue
if ($existing -and $existing.DriverName -ne $driverName) { throw "Existing queue uses a different driver. Refusing to replace it: $PrinterName" }
if ($CheckOnly) {
    $installed = $driverInstalled
    $automatic = $false
    $portInfo = $null
    if ($existing) {
        $c = Get-PrintConfiguration -PrinterName $PrinterName
        $automatic = Test-AutomaticDuplex $c.PrintCapabilitiesXML
        $portInfo = Get-PrinterPort -Name $existing.PortName
    }
    [pscustomobject]@{ Printer = $PrinterName; DriverInstalled = [bool]$installed; DriverFilesFound = $driverFiles; QueueExists = [bool]$existing; AutomaticDuplex = $automatic; PortAddress = $portInfo.PrinterHostAddress; PortNumber = $portInfo.PortNumber; SNMPEnabled = $portInfo.SNMPEnabled } | Format-List
    return
}
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run Install.cmd as administrator, or use an elevated Windows PowerShell.' }
if (@(Get-PrintJob -PrinterName $PrinterName -ErrorAction SilentlyContinue).Count -gt 0) { throw 'This queue has pending jobs. Finish them before installing.' }
$backupDir = Join-Path $env:LOCALAPPDATA ('HP-M427-Printer/Backups/' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
New-Item -ItemType Directory -Path $backupDir -Force | Out-Null
if ($existing) {
    $existing | Export-Clixml (Join-Path $backupDir 'queue.xml')
    Get-PrintConfiguration -PrinterName $PrinterName | Export-Clixml (Join-Path $backupDir 'configuration.xml')
}

if (-not $driverInstalled) {
    $inf = Join-Path $DriverDir 'hpma5a2a_x64.inf'
    # Install only the print INF, not the scanner INFs shipped inside the HP package.
    $driverInstallArgs = 'printui.dll,PrintUIEntry /ia /m "' + $driverName + '" /h "x64" /v "Type 3 - User Mode" /f "' + $inf + '"'
    $process = Start-Process -FilePath "$env:WINDIR\System32\rundll32.exe" -ArgumentList $driverInstallArgs -Wait -PassThru
    if (-not (Get-PrinterDriver -Name $driverName -ErrorAction SilentlyContinue)) { throw "HP driver installation did not complete (process exit $($process.ExitCode)). Resolve any Windows driver-installation prompt and retry." }
}
$portName = "HPM427_RAW_$Address"
$port = Get-PrinterPort -Name $portName -ErrorAction SilentlyContinue
if ($port) {
    if ($port.PrinterHostAddress -ne $Address -or $port.PortNumber -ne 9100 -or [string]$port.Protocol -ne 'RAW' -or $port.SNMPEnabled) { throw "Existing port $portName is not RAW 9100 with SNMP disabled. Inspect it before proceeding." }
} else {
    Add-PrinterPort -Name $portName -PrinterHostAddress $Address -PortNumber 9100 -SNMP 0
}
if ($existing) {
    Set-Printer -Name $PrinterName -PortName $portName
} else {
    Add-Printer -Name $PrinterName -DriverName $driverName -PortName $portName
    Set-PrintConfiguration -PrinterName $PrinterName -PaperSize A4 -DuplexingMode OneSided
}

# HP-specific installed hardware settings, not a generic Windows duplex toggle.
$key = "HKLM:\SYSTEM\CurrentControlSet\Control\Print\Printers\$PrinterName\PrinterDriverData"
$data = Get-ItemProperty -LiteralPath $key
$options = [string[]]$data.InstallableOptions
if (-not ($options -contains 'DuplexUnit=0' -or $options -contains 'DuplexUnit=1')) { throw 'Unexpected HP driver configuration; do not guess the DuplexUnit value.' }
$options | Export-Clixml (Join-Path $backupDir 'InstallableOptions.xml')
if ($null -ne $data.CachedUpdfData) { $data.CachedUpdfData | Export-Clixml (Join-Path $backupDir 'CachedUpdfData.xml') }
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public class HPM427Native {
 [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct Defaults { public string datatype; public IntPtr devmode; public int access; }
 [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool OpenPrinter(string name, out IntPtr handle, ref Defaults defaults);
 [DllImport("winspool.drv", CharSet=CharSet.Unicode)] public static extern int SetPrinterDataEx(IntPtr handle, string key, string value, int type, byte[] data, int size);
 [DllImport("winspool.drv", CharSet=CharSet.Unicode)] public static extern int DeletePrinterDataEx(IntPtr handle, string key, string value);
 [DllImport("winspool.drv")] public static extern bool ClosePrinter(IntPtr handle);
}
'@
$newOptions = [string[]]($options | ForEach-Object { if ($_ -eq 'DuplexUnit=0') { 'DuplexUnit=1' } else { $_ } })
$bytes = [Text.Encoding]::Unicode.GetBytes(($newOptions -join "`0") + "`0`0")
$defaults = New-Object HPM427Native+Defaults
$defaults.access = 4
$handle = [IntPtr]::Zero
if (-not [HPM427Native]::OpenPrinter($PrinterName, [ref]$handle, [ref]$defaults)) { throw "OpenPrinter failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())" }
try {
    $code = [HPM427Native]::SetPrinterDataEx($handle, 'PrinterDriverData', 'InstallableOptions', 7, $bytes, $bytes.Length)
    if ($code -ne 0) { throw "Saving duplex hardware setting failed: $code" }
    $code = [HPM427Native]::DeletePrinterDataEx($handle, 'PrinterDriverData', 'CachedUpdfData')
    if ($code -ne 0 -and $code -ne 2) { throw "Refreshing HP capability cache failed: $code" }
} finally { [void][HPM427Native]::ClosePrinter($handle) }
$config = Get-PrintConfiguration -PrinterName $PrinterName
if (-not (Test-AutomaticDuplex $config.PrintCapabilitiesXML)) { throw 'Automatic duplex is still not advertised. Do not report success or assume CanDuplex means automatic.' }
Get-Printer -Name $PrinterName | Select-Object Name, DriverName, PortName, PrinterStatus | Format-List
Write-Output "Automatic duplex verified. Backup: $backupDir"
if ($TestDuplex) {
    Add-Type -AssemblyName System.Drawing
    $doc = New-Object Drawing.Printing.PrintDocument
    $font = New-Object Drawing.Font('Arial', 24)
    try {
        $doc.PrinterSettings.PrinterName = $PrinterName
        $doc.PrinterSettings.Duplex = [Drawing.Printing.Duplex]::Vertical
        $doc.PrinterSettings.Copies = 1
        $doc.DefaultPageSettings.Landscape = $false
        $doc.DocumentName = 'HP M427 automatic duplex test - 2 pages, 1 sheet'
        $script:testPage = 0
        $doc.add_PrintPage({ param($sender, $e)
            $script:testPage++
            $e.Graphics.DrawString("AUTOMATIC DUPLEX TEST`n`nPAGE $script:testPage OF 2`n`nTOP OF PAGE`n`nExpected: ONE sheet`nNo manual refeeding", $font, [Drawing.Brushes]::Black, 85, 100)
            $e.HasMorePages = $script:testPage -lt 2
        })
        $doc.PrintController = New-Object Drawing.Printing.StandardPrintController
        $doc.Print()
        Write-Output 'Test submitted. A person must verify one sheet, two sides, no manual refeeding.'
    } finally { $doc.Dispose(); $font.Dispose() }
}
