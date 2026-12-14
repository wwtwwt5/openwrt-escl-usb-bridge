# Render one A4 test page through the printer driver into a file (nothing is sent to the printer).
# usage: powershell -File print-to-file.ps1 -Address <print server IP>
param([Parameter(Mandatory = $true)][string]$Address)
[Console]::OutputEncoding = [Text.Encoding]::UTF8
Add-Type -AssemblyName System.Drawing
$name = (Get-Printer | Where-Object { $_.PortName -eq $Address -or $_.PortName -like "*$Address" } | Select-Object -First 1).Name
$out = Join-Path $PSScriptRoot 'test-a4.prn'
$pd = New-Object System.Drawing.Printing.PrintDocument
$pd.PrinterSettings.PrinterName = $name
$pd.PrinterSettings.PrintToFile = $true
$pd.PrinterSettings.PrintFileName = $out
$a4 = $pd.PrinterSettings.PaperSizes | Where-Object Kind -eq 'A4' | Select-Object -First 1
$pd.DefaultPageSettings.PaperSize = $a4
$pd.DocumentName = 'a4-margin-probe'
$pd.add_PrintPage({
    param($s, $e)
    $pen = New-Object System.Drawing.Pen ([System.Drawing.Color]::Black), 1
    $e.Graphics.DrawRectangle($pen, $e.MarginBounds)
    $e.Graphics.DrawString('A4 probe', (New-Object System.Drawing.Font 'Arial', 24), [System.Drawing.Brushes]::Black, 100, 100)
    $e.HasMorePages = $false
})
$ps = $pd.DefaultPageSettings
"printer      : $name"
"paper        : $($ps.PaperSize.PaperName) $($ps.PaperSize.Width)x$($ps.PaperSize.Height) (1/100 in)"
"hard margins : X=$($ps.HardMarginX) Y=$($ps.HardMarginY) (1/100 in)"
"printable    : $($ps.PrintableArea)"
"landscape    : $($ps.Landscape)"
$pd.Print()
Start-Sleep -Seconds 3
if (Test-Path $out) { "output       : $out $((Get-Item $out).Length) bytes" } else { "output       : (no file)" }
"== recent print jobs (PrintService log)"
try {
    Get-WinEvent -LogName 'Microsoft-Windows-PrintService/Operational' -MaxEvents 15 -ErrorAction Stop |
        Where-Object Id -eq 307 | Select-Object -First 8 TimeCreated, Message | Format-List | Out-String -Width 220
} catch { "log not available: $($_.Exception.Message)" }
