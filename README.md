# openwrt-escl-usb-bridge

English | [简体中文](README.zh-CN.md)

Share the **scanner** of an HP multifunction printer that is plugged into the USB port of an OpenWrt router:

- Open `http://<router-ip>:8090/` in a browser and scan. Multi-page documents are combined into one PDF.
- Windows, macOS and phones can discover the scanner automatically via eSCL (AirScan).

You don't need SANE, hplip or HP's closed-source plugin. The whole service is one static binary of about 100 KB.

## Why

With the printer on the router's USB port, printing is easy: `p910nd` serves raw printing on TCP port 9100. Scanning is the hard part:

- The usual route is SANE + hplip. Many HP models also need HP's closed-source plugin, and that plugin has no ARM build, so it can't run on a router.
- Some setups keep the scanner session open all the time. Then HP Smart and other clients on the printer's own network port can no longer scan.

But many HP printers expose more than a print interface on USB. They also have an HTTP-over-USB channel (standard IPP-USB, or HP's own IPP channel), and the printer firmware runs exactly the same eSCL scan server on it as on its network port. So all you need is a thin forwarder: pass each HTTP request from the LAN unchanged over USB, and release the USB interface as soon as the request is done.

## What's in this repository

| Directory | Contents |
|---|---|
| [`escl-usb-bridge/`](escl-usb-bridge/) | **The core.** HTTP-to-USB forwarder written in C, procd init script, uci config, mDNS announcement, web scanning page, tests |
| [`windows-printer/`](windows-printer/) | Windows installer script for the printer (p910nd raw 9100 + HP PCL 6 driver). It fixes the HP driver's "manual duplex only" problem. The driver is not included; download it from HP |
| [`desktop-client/`](desktop-client/) | Desktop eSCL scanning client in Rust + egui (experimental) |
| [`tools/`](tools/) | Troubleshooting tools: `usbhttp-probe` (send an HTTP request over USB to check whether a printer has eSCL), an eSCL scan script, print diagnostics, an A4 ruler test page |

## Web scanning page

- Choose the source (flatbed, feeder single-sided, feeder double-sided), color or grayscale, resolution and paper size.
- **Page-by-page transfer:** every page is fetched separately as JPEG and shown as soon as it arrives. In PDF mode the browser assembles the pages into a PDF, so a big job no longer breaks off mid-transfer as one huge PDF.
- **Continue scanning:** after a paper jam or a cancel, the pages already received are kept. You can scan the rest and still end up with one PDF.
- Delete single pages, or merge every batch on the page into one PDF.
- **Clear outcome:** the page tells you how a job ended, for example canceled on the printer, paper jam, or the printer counted more pages than were received.
- One self-contained HTML file with no external resources, so it works even when the router has no internet access.
- The interface is currently in Chinese.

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

3. **Configure.** If your printer is not an M427fdw, change `usb_id`, `name` and `model` in `/etc/config/escl-usb-bridge`.
4. **Use.** Open `http://<router-ip>:8090/` in a browser.

For automatic discovery the router needs `avahi-daemon`. The bridge does not use libusb; it talks to the kernel's usbdevfs directly. See [escl-usb-bridge/README.md](escl-usb-bridge/README.md) for the full documentation.

## Compatibility

| | Status |
|---|---|
| HP LaserJet MFP M427fdw (USB `03f0:5a2a`) + ImmortalWrt 24.10.3 (aarch64) | Tested. Scanning and printing work at the same time |
| Other printers with IPP-over-USB (`07/01/04`) or an HP IPP channel (`ff/09/01`) and built-in eSCL | Should work, not tested. Reports are welcome |
| Routers with other CPU architectures | Cross-compile with `TARGET=`, not tested on hardware |

## Printing notes

Printing doesn't need anything from this repository; OpenWrt's own `p910nd` is enough. These lessons come from troubleshooting the same setup:

- Only one program can own port 9100. Don't enable the old `luci-app-usb-printer` together with `p910nd`. The former starts another p910nd after every USB re-enumeration and grabs the port.
- When printing a web page or PDF from Chrome, set scaling to **"Fit to printable area"**. "Fit to paper" ignores the printer's hard margins of about 4.23 mm, and table borders near the edge get cut off.
- A freshly installed HP driver may offer only manual duplex. The script in [`windows-printer/`](windows-printer/) fixes that.

## Tests

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py     # web page: mock eSCL server + Playwright (Edge), 13 scenarios
cd desktop-client && cargo test                  # desktop client
```

## License

[MIT](LICENSE).

The HP driver is not part of this repository and is copyrighted by HP. HP and LaserJet are trademarks of HP Inc. This project is not affiliated with HP.
