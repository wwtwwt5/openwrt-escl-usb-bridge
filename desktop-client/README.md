# desktop-client (experimental)

English | [简体中文](README.zh-CN.md)

A lightweight eSCL (AirScan) desktop scanning client for Windows and macOS, written in Rust + egui. Features:

- Continuous scanning from the document feeder
- Experimental forced double-sided request
- Page preview, reordering and deletion
- Multi-page PDF export

The light, card-style interface borrows from macOS's clean look, but doesn't use native macOS controls. The interface is in Chinese.

It can connect to [escl-usb-bridge](../escl-usb-bridge/) or to any eSCL service that needs no authentication. For everyday use, the web scanning page built into escl-usb-bridge is the better choice: it has more features and needs no installation.

## Build and run

With the Rust toolchain installed, run in this directory:

```sh
cargo run --release
cargo test            # protocol parsing and PDF export tests
```

Output:

- Windows: `target/release/hpscan.exe`, runs without a console window
- macOS: `target/release/hpscan`

The macOS build must be made on macOS. There is no signing, notarization or installer yet.

## Connect to a scanner

Enter the full eSCL address in the address field, for example `http://192.168.1.1:8090/eSCL`, and click "连接设备" (connect device).

- Only eSCL services without HTTP authentication are supported. The router's admin account is not a credential for the scan endpoint, and this program never uses or stores it; an address with a user name or password in it is rejected.
- HTTPS uses normal certificate validation. There is no option to skip it.

Put paper in the feeder, choose "输稿器 · 单面" (feeder, single-sided) and click "开始扫描" (start scan). Afterwards you can scan more, reorder pages and export a PDF. Pages are kept in memory only, so export before you close the program.

**Forced double-sided (experimental):** if you choose "输稿器 · 强制双面" (feeder, forced double-sided), the program first shows a warning and asks for confirmation, then sends `scan:Duplex=true`. If the scan service only reports `AdfSimplexInputCaps`, there's no guarantee you get both sides; the scan may fail or return front sides only. Try a few sheets first and check the page count.

**HTTP 409 handling:** when `NextDocument` returns HTTP 409, the program reads `ScannerStatus`. It treats the 409 as a normal end only if all three of these hold; otherwise it reports an error.

- The matching job's state is `Completed`
- The reason is `JobCompletedSuccessfully`
- The printer's count of completed pages is at least the number of pages received

## Current limitations

- Only the read-only endpoints for device capabilities and feeder status have been verified. This client hasn't yet run a scan job on a real device, so single- and double-sided scanning still need real-world testing.
- Not supported yet:
  - Canceling a running job
  - Automatic scanner discovery
  - Authentication
  - Grayscale mode
  - Exporting single page images
  - A signed macOS installer
- PDF pages are RGB JPEG. The program can read JPEG, PNG and TIFF pages and converts them all to JPEG on export.
