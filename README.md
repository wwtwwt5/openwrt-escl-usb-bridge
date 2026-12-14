# openwrt-escl-usb-bridge

把 USB 接在 OpenWrt 路由器上的 HP 多功能一体机的**扫描**功能共享到局域网：

- 浏览器打开 `http://<路由器IP>:8090/` 就能扫描，多页文档自动合成 PDF。
- Windows、macOS、手机可以通过 eSCL（AirScan）自动发现这台扫描仪。

不需要 SANE、hplip，也不需要 HP 闭源插件。主程序是一个约 100 KB 的静态程序。

> **English summary.** A tiny static C daemon for OpenWrt that shares the scanner of a USB-attached HP MFP on the LAN. Many HP printers run the same eSCL (AirScan) server on their USB "IPP over USB" interfaces as on their network port, so the bridge simply forwards HTTP requests over USB. No SANE, hplip or HP binary plugin is needed. It ships a self-contained web scanning page: pages are fetched one by one as JPEG and assembled into a PDF in the browser; scanning can resume after a paper jam. Tested with an HP LaserJet MFP M427fdw on ImmortalWrt 24.10 (aarch64). Docs are in Chinese; issues in English are welcome.

## 为什么做这个

打印机接到路由器的 USB 口以后，打印很好解决，用 p910nd 在 9100 端口提供 RAW 打印就行。扫描就麻烦了：

- 常规方案是 SANE + hplip。很多 HP 机型还要装闭源插件，而这个插件没有 ARM 版本，路由器上跑不了。
- 有些方案会一直占着扫描仪不放。这时打印机网口上的 HP Smart 等客户端就用不了扫描了。

其实很多 HP 机型的 USB 口上，除了打印接口以外，还有 HTTP-over-USB 通道（标准 IPP-USB，或者 HP 私有的 IPP 通道）。打印机固件在这条通道上运行的 eSCL 扫描服务，和网口上的一模一样。所以只需要一个很薄的转发层：把局域网的 HTTP 请求原样通过 USB 转给打印机，每个请求结束就释放 USB。

## 仓库内容

| 目录 | 内容 |
|---|---|
| [`escl-usb-bridge/`](escl-usb-bridge/) | **核心。** C 写的 HTTP→USB 转发服务、procd 启动脚本、uci 配置、mDNS 发布、网页扫描页和测试 |
| [`windows-printer/`](windows-printer/) | Windows 打印客户端安装脚本（p910nd RAW 9100 + HP PCL 6 驱动），会修复 HP 驱动只能手动双面的问题。不含驱动，需要自己从 HP 官网下载 |
| [`desktop-client/`](desktop-client/) | Rust + egui 写的桌面 eSCL 扫描客户端（实验性） |
| [`tools/`](tools/) | 排查工具：`usbhttp-probe`（通过 USB 发 HTTP 请求，确认打印机有没有 eSCL）、eSCL 扫描脚本、打印排查脚本、A4 刻度测试页 |

## 网页扫描页

- 可以选来源（玻璃板、进纸器单面、进纸器双面）、彩色或灰度、分辨率、纸张大小。
- **逐页传输：** 每页单独以 JPEG 传输，扫一页显示一页。选 PDF 时由浏览器把各页拼成 PDF，这样不会因为整份 PDF 太大而在传输途中断掉。
- **继续扫描：** 卡纸或中途取消后，已收到的页面会保留，可以接着扫，最后合成一个 PDF。
- 可以删除单页，也可以把页面上的全部批次合成一个 PDF。
- **结束原因：** 告诉你任务是怎么结束的，比如在打印机上取消、卡纸，或者打印机记录的页数比收到的多。
- 纯前端单文件，不依赖外部资源，路由器断开外网也能用。

## 快速开始

1. **编译。** 需要 [zig](https://ziglang.org/download/) 0.14，Windows（Git Bash）、Linux、macOS 都可以：

   ```sh
   sh escl-usb-bridge/build.sh                          # 默认编译 aarch64
   TARGET=mipsel-linux-musl sh escl-usb-bridge/build.sh # 其他路由器 CPU
   ```

2. **安装。** 把 `escl-usb-bridge/build/pkg/` 下的文件传到路由器，比如 `/tmp/eub-pkg/`，然后执行：

   ```sh
   sh /tmp/eub-pkg/install.sh
   ```

3. **配置。** 如果打印机不是 M427fdw，改 `/etc/config/escl-usb-bridge` 里的 `usb_id`、`name` 和 `model`。
4. **使用。** 浏览器打开 `http://<路由器IP>:8090/`。

路由器上要做 mDNS 自动发现的话，需要装 `avahi-daemon`。本程序不依赖 libusb，直接使用内核的 usbdevfs。完整说明见 [escl-usb-bridge/README.md](escl-usb-bridge/README.md)。

## 兼容性

| | 状态 |
|---|---|
| HP LaserJet MFP M427fdw（USB `03f0:5a2a`）+ ImmortalWrt 24.10.3（aarch64） | 实测可用，扫描和打印可以同时使用 |
| 其他带 IPP-over-USB（`07/01/04`）或 HP IPP 通道（`ff/09/01`）、固件内置 eSCL 的打印机 | 理论上可用，未测试，欢迎反馈 |
| 其他 CPU 架构的路由器 | 用 `TARGET=` 交叉编译即可，未实测 |

## 打印相关的经验

打印不需要本仓库的程序，用 OpenWrt 自带的 `p910nd` 就够了。下面几条是在同一套环境里排查出来的：

- 9100 端口只能有一个程序占用。旧的 `luci-app-usb-printer` 和 `p910nd` 不要同时启用。前者会在每次 USB 重新枚举后另起一个 p910nd 抢端口。
- 在 Chrome 里打印网页或 PDF 时，缩放选 **"适合可打印区域"**。"适合纸张大小"会忽略打印机约 4.23 mm 的硬边距，表格边线会被裁掉。
- HP 驱动新装后可能只能手动双面，用 [`windows-printer/`](windows-printer/) 里的脚本可以修复。

## 测试

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py     # 网页扫描页：模拟 eSCL 服务 + Playwright（Edge），13 个场景
cd desktop-client && cargo test                  # 桌面客户端
```

## 许可证

[MIT](LICENSE)。

HP 驱动不在本仓库内，版权归 HP 所有。HP 和 LaserJet 是 HP Inc. 的商标，本项目与 HP 没有关联。
