# openwrt-escl-usb-bridge

English | [简体中文](README.zh-CN.md)

Share both **driverless printing (Web + AirPrint / Mopria IPP)** and **scanning (Web + eSCL / AirScan)** of an HP multifunction printer plugged into the USB port of an OpenWrt router:

- Open `http://<router-ip>:8090/` in a browser to **drag-and-drop print** (PDF, images, or `Ctrl+V` pasted screenshots) or switch to **Scan** (`#scan`) to scan multi-page PDFs.
- iPhone / iPad (**AirPrint**), Android (**Mopria**), macOS and Windows can discover and print directly via standard IPP (`http://<router-ip>:631/ipp/print`, `_ipp._tcp` + `_universal._sub._ipp._tcp`) with no drivers.
- Windows, macOS and phones can discover the scanner automatically via eSCL / AirScan (`_uscan._tcp`).
- Leaves OpenWrt's `p910nd` (TCP port `9100`, kernel `usblp` driver) completely untouched, so existing RAW print drivers keep working side by side.

You don't need CUPS, SANE, hplip or HP's closed-source plugin. The whole service is one static binary of about 118 KB with zero disk spooling (idle RSS < 0.2 MB).

## Why

With an HP MFP on an OpenWrt router's USB port, `p910nd` gives you raw TCP 9100 printing, which still requires OS-specific drivers and provides no mobile printing or scanning:

- Running CUPS + SANE + hplip on a router takes tens of megabytes of flash/RAM, writes spool files to storage, and HP's closed-source scanner plugin has no ARM build.
- Some bridges hold the USB scanner interface open permanently, locking out HP Smart and other clients on the printer's own network port.

Many HP MFPs expose HTTP-over-USB channels alongside the `usblp` print interface (standard IPP-USB `07/01/04` or HP's vendor IPP channel `ff/09/01`). On those channels, the printer firmware serves the exact same **IPP 2.0 print server** (`/ipp/print`) and **eSCL scan server** (`/eSCL/`) as on its network port. So all you need is a thin streaming forwarder that claims one IPP channel per HTTP request, never touches the kernel-bound `usblp` interface, and releases USB immediately when each request finishes.

## What's in this repository

| Directory | Contents |
|---|---|
| [`escl-usb-bridge/`](escl-usb-bridge/) | **The core.** C HTTP/IPP/eSCL-to-USB streaming bridge (v1.1.0), built-in unicast mDNS AirPrint responder, procd init script, uci config, Avahi service templates, unified web print & scan page, tests |
| [`windows-printer/`](windows-printer/) | Windows installer script for traditional raw printing (p910nd port 9100 + HP PCL 6 driver). Fixes the HP driver's "manual duplex only" problem. Driver binaries are not included; download them from HP |
| [`desktop-client/`](desktop-client/) | Desktop eSCL scanning client in Rust + egui (experimental) |
| [`tools/`](tools/) | Troubleshooting tools: `usbhttp-probe` (send an HTTP request over USB to check whether a printer has IPP/eSCL), an eSCL scan script, IPP/print diagnostics, an A4 ruler test page |

## Unified web print & scan page

One self-contained HTML file (`escl-usb-bridge/files/www/index.html`) with no external resources, so it works even when the router has no internet access (the UI is currently in Chinese):

- **Print (default tab):**
  - Drag and drop (or paste via `Ctrl+V`) PDF files or images (`JPG`, `PNG`, `WebP`, `BMP`) from anywhere on the page.
  - **PDF direct printing:** streams native `application/pdf` over IPP (`Create-Job` + `Send-Document`) with copies, automatic duplex (long-edge / short-edge), tray selection, fit/fill scaling, orientation, page ranges, live upload progress, job status polling and cancel.
  - **Multi-image layout printing:** thumbnail grid with 90° rotation, reorder and delete; auto-corrects EXIF orientation, converts to grayscale and assembles a multi-page A4 PDF right in the browser (works with automatic duplex).
  - Live printer status bar showing paper tray readiness and toner percentage.
  - Clear guidance for Office files (`.docx`/`.xlsx`/`.pptx`): advises saving as PDF or using the PC driver rather than trying to run LibreOffice on a router.
- **Scan (`#scan` tab) & one-click copy:**
  - Choose source (flatbed, feeder single-sided, feeder double-sided), color or grayscale, resolution and paper size.
  - **Page-by-page transfer:** every page is fetched as JPEG and shown as it arrives; in PDF mode the browser assembles the PDF locally so large stacks never fail mid-transfer.
  - **Continue scanning, edit, merge & copy:** keep pages after a jam or cancel, delete single pages, merge all batches into one PDF, or click **"打印这份" (Print this)** to send a scanned batch straight to the printer.

## Driverless mobile printing (AirPrint & Mopria)

- Listens on standard IPP port `631` (as well as `:8090`, IPv4 + scoped IPv6) and forwards whitelisted IPP 2.0 print/query/cancel operations to `/ipp/print` (blocking `Print-URI`, `Send-URI` and administrative operations with `403`).
- Publishes `_ipp._tcp`, `_universal._sub._ipp._tcp` (Apple AirPrint) and `_print._sub._ipp._tcp` (Mopria) via Avahi.
- **Built-in unicast mDNS AirPrint responder (`-M`):** Avahi 0.8 ignores the RFC 6762 QU (`0x8001`) unicast-response flag that iOS sets and always replies via multicast, which many Wi-Fi routers/APs drop on downlink to phones. The bridge joins `224.0.0.251:5353` alongside Avahi and replies strictly via direct unicast UDP (pure IPv4) to querying peers, resolving iOS "No AirPrint Printers Found" without conflicting with Avahi.
- **Zero-disk streaming:** uses a fixed ~128 KB RAM pipeline with 16 KB 512-byte-aligned USB bulk writes and 64 KB chunk coalescing (streaming cap 512 MB for large multi-page 600 dpi AirPrint URF jobs). Nothing is ever written to `/overlay` or `/tmp`.

## Quick start

1. **Build.** You need [zig](https://ziglang.org/download/) 0.14. Windows (Git Bash), Linux and macOS all work:

   ```sh
   sh escl-usb-bridge/build.sh                          # aarch64 by default
   TARGET=mipsel-linux-musl sh escl-usb-bridge/build.sh # other router CPUs
   ```

2. **Install.** Copy the files in `escl-usb-bridge/build/pkg/` to the router, for example to `/tmp/eub-pkg/`, then run:

   ```sh
   sh /tmp/eub-pkg/install.sh
   ```

3. **Configure.** If your printer is not an M427fdw, change `usb_id`, `name`, `print_name` and `model` in `/etc/config/escl-usb-bridge`.
4. **Use.** Open `http://<router-ip>:8090/` in a browser, or pick the AirPrint/Mopria printer directly from your phone.

For standard mDNS discovery the router needs `avahi-daemon`. The bridge does not use libusb; it talks to the kernel's `usbdevfs` directly. See [escl-usb-bridge/README.md](escl-usb-bridge/README.md) for the full documentation.

## Compatibility

| | Status |
|---|---|
| HP LaserJet MFP M427fdw (USB `03f0:5a2a`) + ImmortalWrt 24.10.3 (aarch64) | Tested. Web print, iOS AirPrint, eSCL scan and `p910nd` (port 9100) all work concurrently |
| Other printers with IPP-over-USB (`07/01/04`) or an HP IPP channel (`ff/09/01`) and built-in IPP/eSCL | Should work, not tested. Reports are welcome |
| Routers with other CPU architectures | Cross-compile with `TARGET=`, not tested on hardware |

## Traditional port 9100 printing notes

If you also keep OpenWrt's `p910nd` (TCP 9100) running for PC native drivers (for example Office documents), it coexists cleanly with `escl-usb-bridge` because `p910nd` uses USB interface 1 (`usblp`) while `escl-usb-bridge` only claims driverless IPP interfaces (5/6):

- Only one program can own port 9100. Don't enable the old `luci-app-usb-printer` together with `p910nd`. The former starts another `p910nd` after every USB re-enumeration and grabs the port.
- When printing a web page or PDF from Chrome via the PC driver, set scaling to **"Fit to printable area"**. "Fit to paper" ignores the printer's hard margins of about 4.23 mm, and table borders near the edge get cut off.
- A freshly installed HP driver may offer only manual duplex. The script in [`windows-printer/`](windows-printer/) fixes that.

## Tests

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py     # web page: mock eSCL + IPP 2.0 server + Playwright (Edge), 19 scenarios
cd desktop-client && cargo test                  # desktop client
```

## License

[MIT](LICENSE).

The HP driver is not part of this repository and is copyrighted by HP. HP and LaserJet are trademarks of HP Inc. This project is not affiliated with HP.
