# escl-usb-bridge

English | [简体中文](README.zh-CN.md)

Shares both the **IPP 2.0 print service** and **eSCL (AirScan) scan service** of a USB-attached HP multifunction printer from an OpenWrt router to the LAN. The printer firmware already runs both services over its IPP-over-USB channels; this program streams safe LAN HTTP/IPP/eSCL requests to them over USB without CUPS, SANE, hpaio or HP's closed-source plugin.

- Unified web Print & Scan page: `http://<router-ip>:8090/` (defaults to Print; `#scan` opens Scan directly)
- Standard IPP / AirPrint / Mopria endpoint: `http://<router-ip>:631/ipp/print` (also served on `:8090/ipp/print`), advertised via Avahi (`_ipp._tcp` + `_universal._sub._ipp._tcp` + `_print._sub._ipp._tcp`) and a built-in unicast mDNS AirPrint responder
- Standard eSCL scan endpoint: `http://<router-ip>:8090/eSCL/`, advertised via mDNS (`_uscan._tcp`)

## How it works

```
LAN PC / phone ──HTTP──▶ escl-usb-bridge ──USB if5/6 (IPP-over-USB)──▶ Built-in IPP 2.0 print & eSCL scan in firmware
                         (:8090 / :631)                                         ▲
PC RAW driver  ──9100──▶ p910nd ───────────USB if1 (usblp, untouched)──────────┤
Network clients (e.g. HP Smart) ──────────────────── Printer Ethernet ─────────┘
```

The tested HP LaserJet MFP M427fdw exposes 7 USB interfaces:

| Interface | Purpose |
|---|---|
| 0 | HP SCAN (proprietary scan protocol, not used here) |
| 1 | Printing (kernel `usblp` driver, used by `p910nd` on port 9100) |
| 2 | Fax |
| 3, 4 | LEDM (HP's device management interface) |
| 5, 6 | IPP (HTTP-over-USB channels) |

Interfaces 5 and 6 carry HTTP over USB, where the printer firmware serves the exact same IPP 2.0 and eSCL services as on its network port. The bridge selects channels by interface class rather than hardcoded numbers:

- HP vendor IPP channel: class/subclass/protocol `ff/09/01`
- Standard IPP-USB: `07/01/04`

**Design rules**

- **Per-request USB lease:** the device is opened and one IPP channel claimed only for a single HTTP request, then immediately released. Nothing is held while idle.
- **Port 9100 (`p910nd`) isolation:** interfaces bound to a kernel driver (`usblp` on interface 1) are never touched, and device-level USB resets are never issued.
- **Shared firmware queue:** print and scan jobs from this bridge, `p910nd` (port 9100) and the printer's own network port are arbitrated cleanly by the printer firmware as equal clients.
- **Zero-disk streaming:** large IPP uploads stream through a fixed ~128 KB RAM pipeline using 16 KB 512-byte-aligned USB bulk writes and 64 KB HTTP chunk coalescing (supporting `Content-Length`, `Transfer-Encoding: chunked` and `Expect: 100-continue`, up to 512 MB for multi-page 600 dpi AirPrint URF jobs). Nothing is ever written to `/overlay` or `/tmp` (idle RSS < 0.2 MB).
- **Concurrency protection:** a single upload mutex serializes large document transfers (`Print-Job` / `Send-Document` / `>64 KB`) so at least one USB IPP channel always remains free for status polling and eSCL scanning.
- **Security allowlist:** `/ipp/print` only allows print, query and cancel operations (`Print-Job`, `Validate-Job`, `Create-Job`, `Send-Document`, `Cancel-Job`, `Get-Job-Attributes`, `Get-Jobs`, `Get-Printer-Attributes`). `Print-URI`, `Send-URI` and admin operations are rejected with `403`, non-`application/ipp` with `415`, and embedded printer admin pages are never exposed.
- **Auto-recovery across USB re-enumeration:** the device is looked up in sysfs on every request, so sleep/wake USB re-enumeration requires no restart.

## Web print & scan page

`files/www/index.html` is a single self-contained HTML file with zero external resources (interface currently in Chinese).

- **Print (default tab):**
  - Global drag-and-drop overlay and `Ctrl+V` screenshot paste from any tab.
  - **Direct PDF printing:** sends native `application/pdf` over IPP (`Create-Job` + `Send-Document`, up to the printer's 75 MB PDF limit) with copies, automatic duplex (long-edge / short-edge), tray selection, scaling, orientation, page ranges, upload progress bar, job polling and cancel. Rejects encrypted PDFs and oversized files before upload.
  - **Multi-image printing:** accepts `JPG` / `PNG` / `WebP` / `BMP` with thumbnail preview, 90° rotation, reorder and removal; corrects EXIF orientation, converts to grayscale and generates a multi-page A4 PDF in the browser (compatible with automatic duplex).
  - Unified header status showing ready paper tray and toner percentage.
- **Scan (`#scan` tab) & one-click copy:**
  - Source (flatbed, feeder single-sided, feeder double-sided), color or grayscale, A4 or Letter, and resolutions from the printer's capabilities.
  - **Page-by-page transfer:** fetches one JPEG per page and assembles PDFs locally in the browser, preventing mid-transfer failures on large stacks.
  - **Continue scanning, edit, merge & copy:** keep pages after a jam or cancel, delete single pages, merge all batches into one PDF, or click **"打印这份"** to send a scanned batch straight to the Print tab.
  - All in-browser preview/PDF `ObjectURL`s are revoked on clear or page close.

## Files

| Path on the router | Source | Description |
|---|---|---|
| `/usr/sbin/escl-usb-bridge` | `src/escl-usb-bridge.c` | Main program v1.1.0, statically linked (musl), about 118 KB |
| `/etc/init.d/escl-usb-bridge` | `files/escl-usb-bridge.init` | procd init script, START=96, auto-restarts on crash |
| `/etc/config/escl-usb-bridge` | `files/escl-usb-bridge.config` | uci config; existing config is preserved on upgrade |
| `/usr/share/escl-usb-bridge/index.html` | `files/www/index.html` | Unified web print & scan page |
| `/etc/avahi/services/escl-usb-scanner.service` | generated by init script | mDNS scanner announcement (`_uscan._tcp`); removed on stop |
| `/etc/avahi/services/escl-usb-printer.service` | generated by init script | mDNS printer announcement (`_ipp._tcp` + `_universal._sub._ipp._tcp` + `_print._sub._ipp._tcp`); removed on disable/stop |

The install script registers the binary, init script and web directory in `/etc/sysupgrade.conf` (`/etc/config` is preserved automatically). Avahi XML files are compared with `cmp -s` before writing to avoid unnecessary flash wear.

## Build, install, uninstall

Requires [zig](https://ziglang.org/download/) 0.14 on Windows, Linux or macOS:

```sh
sh build.sh                                    # zig on PATH, builds for aarch64 by default
ZIG=/path/to/zig sh build.sh                   # explicit path to zig
TARGET=mipsel-linux-musl sh build.sh           # other router CPUs: arm-linux-musleabihf, x86_64-linux-musl, ...
```

Copy `build/pkg/` to the router (for example `/tmp/eub-pkg/`) and run:

```sh
sh /tmp/eub-pkg/install.sh          # install or upgrade; enables autostart and starts the service
sh /tmp/eub-pkg/uninstall.sh        # uninstall; add --purge to also delete the config
```

Router requirements:

- USB host support (`kmod-usb-core`, present by default on OpenWrt).
- `avahi-daemon` (`avahi-dbus-daemon` or `avahi-nodbus-daemon`) for standard multicast mDNS discovery.

The bridge does not use libusb; it talks directly to the kernel's `usbdevfs`.

## Configuration

```sh
uci show escl-usb-bridge
uci set escl-usb-bridge.main.ipp_mdns='0'; uci commit escl-usb-bridge   # web printing only, no mDNS printer broadcast
/etc/init.d/escl-usb-bridge restart
```

| Option | Default | Description |
|---|---|---|
| `enabled` | `1` | Set to `0` to disable the service and remove all mDNS announcements |
| `interface` | `lan` | Listen on this interface's IPv4 address (and scoped IPv6); reloads on address change |
| `port` | `8090` | Primary HTTP port for Web UI, eSCL and `/ipp/print` |
| `ipp_enabled` | `1` | Set to `0` to disable `/ipp/print` forwarding (scanner-only mode) |
| `ipp_port` | `631` | Dedicated standard IPP/AirPrint TCP port (`0` = reuse `port`) |
| `ipp_mdns` | `1` | Set to `0` to disable `_ipp._tcp` Avahi & unicast AirPrint mDNS announcements |
| `name` | `HP M427fdw Scanner (USB)` | Scanner name shown via mDNS; must not contain `& < >` |
| `print_name` | `HP M427fdw Printer (AirPrint)` | Printer name shown in AirPrint / Mopria / mDNS; must not contain `& < >` |
| `model` | `HP LaserJet MFP M427fdw` | Written into mDNS TXT records |
| `uuid` | empty | Optional: printer's `<scan:UUID>` / IPP UUID, written into mDNS TXT records |
| `usb_id` | `03f0:5a2a` | Printer `vid:pid`; empty = first USB device with an IPP-over-USB interface |
| `debug` | `0` | Set to `1` to log routine status queries and unicast mDNS replies |

For a different printer model, update `usb_id`, `name`, `print_name` and `model`.

## Logs and troubleshooting

```sh
logread -e escl-usb-bridge          # one line per request: client IP, method/IPP op + doc format, status, bytes, ms, interface
/etc/init.d/escl-usb-bridge status
curl http://<router-ip>:8090/eSCL/ScannerStatus
```

- **`503 printer not connected`:** the printer is off, unplugged or re-enumerating over USB. Wait a few seconds; it recovers automatically.
- **Page reports scanner/printer busy:** another client (HP Smart, port 9100 or another browser) is currently using the printer.
- **`discarded N stale bytes`:** a prior exchange ended abruptly and the bridge drained leftover data from the USB pipe before reusing it.
- **iOS cannot find AirPrint printer:** verify `ipp_mdns='1'`, the phone is on the same LAN subnet with proxy/VPN disabled, and `logread -e escl-usb-bridge` shows `mdns unicast AirPrint responder active`.

## Tests

Requires [uv](https://docs.astral.sh/uv/) and Microsoft Edge locally. From the repository root:

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py                                  # offline: mock eSCL + IPP 2.0 + Playwright, 19 scenarios
uv run escl-usb-bridge/test/check_pdf_xref.py escl-usb-bridge/test/out/*.pdf  # strict PDF xref offset check
uv run escl-usb-bridge/test/mdns_browse.py                                    # browse _uscan._tcp, _ipp._tcp and _universal._sub._ipp._tcp
uv run escl-usb-bridge/test/real_scan_test.py --base http://<router-ip>:8090/ # real hardware scan test
```

`web_page_test.py` runs 19 offline scenarios (6 print/copy tests + 13 scan regression tests), all passing with zero page errors.

### Hardware test results (HP LaserJet MFP M427fdw + ImmortalWrt 24.10.3, aarch64)

| Test | Result |
|---|---|
| Live IPP 2.0 capability probe (`/ipp/print`) | Native `application/pdf` (75 MB), `image/urf` (`airprint-1.4`), `application/PCLm`, `image/jpeg`, automatic duplex, page ranges, toner level |
| 2-page Chinese A4 PDF automatic duplex (`Create-Job` + `Send-Document`) | Transferred in 322 ms; crisp Chinese text, 1 physical sheet front + back |
| IPP URI rewriting + chunked & `Expect: 100-continue` | `printer-uri-supported`, `printer-icons` and `job-uri` rewritten cleanly; split chunked requests coalesced and accepted (`0x0000`) |
| IPP security allowlist | `Print-URI`, `Send-URI`, `Pause-Printer`, `Purge-Jobs` blocked with `403`; wrong Content-Type returns `415` |
| `Create-Job` → `Cancel-Job` while holding TCP 9100 open | Both IPP and eSCL on if5/if6 return `200`; `p910nd` on `/dev/usb/lp0` unaffected |
| iOS AirPrint end-to-end discovery & printing | Unicast mDNS responder immediately discovered by iPhone; `Validate-Job` → `Create-Job` → `Send-Document` printed cleanly |
| Storage & memory footprint after 73 MB AirPrint job | Zero files written to `/overlay` or `/tmp`; process idle RSS = 184 KB |
| Feeder duplex scan (200 dpi gray / 300 dpi color JPEG) & flatbed PDF | 2 pages in 6–10 s; 1-page PDF in 11 s; returns to Idle immediately |
| 40 sequential + 16 concurrent scan requests & `kill -9` recovery | All `200`; procd restarts within 5 s |
| 37 USB re-enumerations over 2.5 days | Recovered automatically with no restart |

Four firmware/network quirks discovered during development, all handled in code:

1. **Zero-length USB IN packets (ZLPs):** the printer sends long runs of ZLPs while preparing data. They mean "nothing yet", not EOF; timeouts only measure gaps between real data bytes.
2. **`usbfs` sysfs driver name:** after claiming a USB interface through `usbdevfs`, sysfs shows `driver -> usbfs`. That is not a kernel driver and must not cause the interface to be skipped.
3. **Chunked IPP header coalescing:** the HP M427fdw IPP parser rejects an IPP attribute block split across multiple HTTP chunks (`0x0400`). The bridge buffers the first 16 KB (`USB_CHUNK`) so the entire IPP header stays in chunk 1 (and requests ≤ 16 KB convert cleanly to `Content-Length`), and packs outgoing streams into 16 KB 512-byte-aligned USB bulk writes to avoid thousands of tiny 2–6 byte chunk-framing short packets.
4. **iOS AirPrint over multicast-dropping Wi-Fi:** Avahi 0.8 replies via multicast even when iOS sets the RFC 6762 QU (`0x8001`) unicast-response bit, and many Wi-Fi routers drop downlink mDNS multicast frames to phones. The built-in unicast mDNS thread (`-M`) listens on `224.0.0.251:5353` alongside Avahi (`SO_REUSEADDR`) and sends compact pure-IPv4 unicast UDP replies only to remote queriers (ignoring self/loopback), avoiding Avahi name conflicts.

## Not yet verified

- Simultaneous use with HP Smart on the printer's network port under load.
- Full router reboot recovery test (init script follows standard procd conventions).
- Other HP MFP models (test first with `tools/usbhttp-probe` and open an issue with your findings).
