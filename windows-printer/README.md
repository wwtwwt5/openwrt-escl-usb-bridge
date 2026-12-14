# Windows printer installer script

English | [简体中文](README.zh-CN.md)

For this setup: an HP LaserJet MFP M427fdw (or another M426f/M427f model) is connected to a router over USB, and the router serves raw printing on TCP 9100 with p910nd. This script installs the printer on a Windows x64 PC and fixes the HP driver's "manual duplex only" problem.

**The HP driver is not included in this repository.** It is HP's closed-source software; download it yourself from HP (see below).

## Get the driver

1. On the [HP support site](https://support.hp.com/), search for "HP LaserJet Pro MFP M426f-M427f" and download the **PCL 6 Print Driver (no installer)**. The script was tested with this version:

   ```text
   HP_LJ_Pro_MFP_M426f-M427f-PCL6_Print_Driver_no_Installer-19133_904-606_1_2.exe
   SHA256: 9eb7b6aa9dcde6445271182653a7815f9d651cf6fd9478913c5d1f61c9d570b4
   ```

2. Extract the EXE into a `driver\` folder in this directory. After extracting, `hpma5a2a_x64.inf` should be at the top level of that folder. You can extract it with 7-Zip, or run the EXE and copy the files it extracts.
3. The script checks the SHA256 of all 59 files against `driver-manifest.json`. If the version doesn't match, it stops without installing.

If the `HP LaserJet Pro MFP M426f-M427f PCL 6` driver is already installed on the PC, you can skip this step.

## Install

Open **64-bit Windows PowerShell** as administrator and change to this directory:

```powershell
# Read-only check: driver files, network, installed driver and queue. Installs nothing, prints nothing, needs no admin rights
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -CheckOnly

# Install (use your router's IP)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1

# Custom queue name, or the driver in another folder
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -PrinterName "Office printer" -DriverDir D:\hp-driver

# Send a two-page automatic duplex test after installing (uses one sheet)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -TestDuplex
```

You can also right-click `Install.cmd`, choose "Run as administrator", and enter the router's IP when asked.

What the script does:

- Installs only the x64 print INF from the driver package (`hpma5a2a_x64.inf`), none of the scanner INFs.
- Creates a raw 9100 port `HPM427_RAW_<IP>` with SNMP status monitoring turned off.
- New queues default to A4, single-sided.
- Reuses an existing queue with the same name and driver. A same-name queue with a different driver is never overwritten; the script stops instead.
- Doesn't change the default printer. It also stops if the queue still has pending jobs.
- Before changing anything, backs up the queue and the HP driver settings to `%LOCALAPPDATA%\HP-M427-Printer\Backups\<timestamp>`.

Requirements: Windows x64, 64-bit Windows PowerShell 5.1, the Print Spooler service and the PrintManagement module. macOS, Windows ARM64 and 32-bit Windows are not supported. This is HP's driver from 2019, and newer Windows security policies may refuse to install it.

## Why the duplex setting needs fixing

This printer does support automatic duplex. But a freshly installed HP driver may set `DuplexUnit` to 0 in `InstallableOptions`, and then the print dialog only offers manual duplex. Ticking "print on both sides", or writing `DuplexUnit=1` alone, is not enough. The script does this:

1. Through the Windows `SetPrinterDataEx` API, changes `DuplexUnit=0` to `DuplexUnit=1` in `PrinterDriverData/InstallableOptions`, keeping all other options.
2. Through `DeletePrinterDataEx`, deletes this queue's `CachedUpdfData`, so the HP driver rebuilds its capability cache.
3. Reads `PrintCapabilitiesXML` again and reports success only when the driver advertises automatic duplex (`psk:Automatic`).

If an application still shows manual duplex, close it and open it again.

## Printing tips

- **When printing a web page or PDF from Chrome, set scaling to "Fit to printable area", not "Fit to paper".** "Fit to paper" scales the content to the full 210×297 mm sheet and ignores the printer's hard margins of about 4.23 mm, so table borders near the edge get cut off. Downloading the PDF and printing it from another viewer doesn't have this problem.
- Only one program on the router may own port 9100. Don't enable an old print service such as `luci-app-usb-printer` together with p910nd, or after a USB re-enumeration the other program may grab the port.

## Troubleshooting

- **Can't connect to port 9100:** check whether the router's IP changed, whether the USB cable is plugged in, and whether p910nd is bound to the router's current address (`uci show p910nd`).
- **Driver installation fails:** note the exact error, then check admin rights, the system architecture and Windows driver policies.
- **The queue is empty but nothing printed:** look at the printer's panel for missing paper or a paper size mismatch. A submitted job doesn't mean the page actually printed.

## Use as an AI assistant skill

`SKILL.md` is written for AI assistants that support Agent Skills. Copy this whole directory (including `scripts`, `driver-manifest.json` and the `driver\` folder you downloaded) into the assistant's skills directory, and the assistant can install and troubleshoot the printer for you. `SKILL.md` is in Chinese.
