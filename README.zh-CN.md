# openwrt-escl-usb-bridge

[English](README.md) | 简体中文

把 USB 接在 OpenWrt 路由器上的 HP 多功能一体机的**免驱打印（网页拖拽 + 手机 AirPrint / Mopria）**与**扫描（网页 + eSCL / AirScan）**同时共享到局域网：

- 浏览器打开 `http://<路由器IP>:8090/` 就能**拖拽打印**（PDF、图片、`Ctrl+V` 粘贴截图），或切到「扫描」（`#scan`）连续扫描合成多页 PDF。
- iPhone / iPad（**隔空打印 AirPrint**）、Android（**Mopria**）、macOS 与 Windows 可以通过标准 IPP（`http://<路由器IP>:631/ipp/print`，`_ipp._tcp` + `_universal._sub._ipp._tcp`）免驱自动发现并直接打印。
- 电脑和手机可以通过 eSCL（AirScan，`_uscan._tcp`）自动发现扫描仪。
- 完全不碰 OpenWrt 自带的 `p910nd`（TCP 9100 端口、内核 `usblp` 驱动），电脑原有 9100 打印驱动与本服务并存互不影响。

不需要 CUPS、SANE、hplip，也不需要 HP 闭源插件。主程序是一个约 118 KB 的静态可执行文件，全程**零落盘**纯内存流式转发（空闲常驻内存 < 0.2 MB）。

## 为什么做这个

把一体机接到路由器 USB 口以后，传统的 `p910nd` 只提供 9100 RAW 端口，电脑需要装驱动，手机也无法隔空打印，扫描更是麻烦：

- 常规方案（CUPS + SANE + hplip）占用大量路由器闪存和内存，打印缓存落盘有爆空间风险，且 HP 闭源扫描插件没有 ARM 版本。
- 有些方案会一直占着 USB 扫描接口不放，导致打印机网口上的 HP Smart 等客户端无法工作。

其实很多 HP 机型的 USB 口上，除了内核 `usblp` 打印接口以外，还带有 HTTP-over-USB 通道（标准 IPP-USB `07/01/04`，或 HP 私有 IPP 通道 `ff/09/01`）。打印机固件在这条通道上同时提供和网口版完全一致的 **IPP 2.0 打印服务（`/ipp/print`）** 与 **eSCL 扫描服务（`/eSCL/`）**。所以只需要一个很薄的流式转发层：每次 HTTP 请求按需认领一条无内核驱动占用的 IPP 通道，绝不碰 `usblp`，请求结束立刻释放 USB。

## 仓库内容

| 目录 | 内容 |
|---|---|
| [`escl-usb-bridge/`](escl-usb-bridge/README.zh-CN.md) | **核心。** C 写的 HTTP/IPP/eSCL→USB 流式转发服务（v1.1.0）、内置单播 mDNS AirPrint 响应器、procd 启动脚本、uci 配置、Avahi 服务模板、网页打印与扫描合一页面及测试 |
| [`windows-printer/`](windows-printer/README.zh-CN.md) | Windows 传统打印客户端安装脚本（p910nd RAW 9100 + HP PCL 6 驱动），会修复 HP 驱动只能手动双面的问题。不含驱动，需要自己从 HP 官网下载 |
| [`desktop-client/`](desktop-client/README.zh-CN.md) | Rust + egui 写的桌面 eSCL 扫描客户端（实验性） |
| [`tools/`](tools/) | 排查工具：`usbhttp-probe`（通过 USB 发 HTTP 请求确认打印机是否支持 IPP/eSCL）、eSCL 扫描脚本、IPP/打印排查脚本、A4 刻度测试页 |

## 网页打印与扫描合一页

纯前端单文件（`escl-usb-bridge/files/www/index.html`），不依赖任何外部资源，路由器断开外网也能用：

- **打印（默认标签页）：**
  - 页面任意位置拖拽（或 `Ctrl+V` 粘贴截图）即可送入 PDF 或图片（`JPG` / `PNG` / `WebP` / `BMP`）。
  - **PDF 原生直打：** 通过 IPP（`Create-Job` + `Send-Document`）原样直通，支持份数、自动双面（长边/短边）、纸盒选择、缩放适配、方向、页码范围、实时上传进度条、任务状态跟踪与中途取消。
  - **多图排版打印：** 缩略图预览支持 90° 旋转、拖拽排序与移除；浏览器端自动 EXIF 纠偏、转黑白灰度并合成多页 A4 PDF（天然支持自动双面）。
  - 顶部状态栏实时显示纸盒装纸与碳粉余量。
  - 拖入 Office 文件（`.docx`/`.xlsx`/`.pptx`）时清晰提示另存为 PDF 或使用电脑驱动打印，不在路由器上折腾重型文档转换。
- **扫描（`#scan` 标签页）与一键复印：**
  - 支持玻璃板、进纸器单面/双面、彩色/灰度、分辨率与纸张选择。
  - **逐页传输：** 每页以 JPEG 单独获取、扫一页显示一页；选 PDF 时由浏览器本地拼装，避免整份大 PDF 传输中断导致丢页。
  - **继续扫描、整理合并与复印：** 卡纸或取消后保留已扫页继续补扫，支持删除单页、全部合成一个 PDF，或直接点「**打印这份**」一键复印。

## 手机免驱打印（AirPrint / Mopria）

- 监听标准 IPP `631` 端口（同时兼容 `:8090`，支持 IPv4 + 绑定接口的 IPv6），对 `/ipp/print` 实施操作码白名单（仅放行打印/查询/取消操作，拦截 `Print-URI`、`Send-URI` 和管理类操作并返回 `403`）。
- 通过 Avahi 发布 `_ipp._tcp`、`_universal._sub._ipp._tcp`（Apple AirPrint）与 `_print._sub._ipp._tcp`（Mopria）。
- **内置单播 mDNS AirPrint 响应器（`-M`）：** Avahi 0.8 即使收到 iOS 带 RFC 6762 QU（`0x8001`）单播标志的查询，也仍只发组播回包；而许多 Wi-Fi 路由器/AP 会丢弃下行给手机的组播帧导致搜不到隔空打印机。本服务与 Avahi 共享监听 `224.0.0.251:5353`，仅向查询端回复紧凑的纯 IPv4 单播 UDP 包，彻底解决 iPhone 搜不到打印机的问题且不触发 Avahi 冲突。
- **零落盘流式转发：** 固定 ~128 KB 内存管道配合 16 KB 512 字节对齐 USB 写入与 64 KB chunk 合并（流式上限 512 MB，适配多页 600 dpi AirPrint URF 栅格流），绝不向路由器 `/overlay` 或 `/tmp` 写入打印缓存文件。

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

3. **配置。** 如果打印机不是 M427fdw，修改 `/etc/config/escl-usb-bridge` 里的 `usb_id`、`name`、`print_name` 和 `model`。
4. **使用。** 浏览器打开 `http://<路由器IP>:8090/`，或直接在手机系统打印菜单中选择隔空打印机。

路由器上做完整 mDNS 自动发现需要装 `avahi-daemon`。本程序不依赖 libusb，直接使用内核的 `usbdevfs`。完整说明见 [escl-usb-bridge/README.zh-CN.md](escl-usb-bridge/README.zh-CN.md)。

## 兼容性

| | 状态 |
|---|---|
| HP LaserJet MFP M427fdw（USB `03f0:5a2a`）+ ImmortalWrt 24.10.3（aarch64） | 实测可用，网页打印、iOS 隔空打印、eSCL 扫描与 `p910nd`（9100 端口）并发互不干扰 |
| 其他带 IPP-over-USB（`07/01/04`）或 HP IPP 通道（`ff/09/01`）、固件内置 IPP/eSCL 的打印机 | 理论上可用，未测试，欢迎反馈 |
| 其他 CPU 架构的路由器 | 用 `TARGET=` 交叉编译即可，未实测 |

## 传统 9100 端口打印经验

如果电脑上仍保留 OpenWrt 的 `p910nd`（TCP 9100）搭配原厂驱动打印（例如直接打印 Office 文档），它和 `escl-usb-bridge` 天然隔离（`p910nd` 用接口 1 的 `usblp`，本服务只用无驱动占用的接口 5/6）：

- 9100 端口只能有一个程序占用。旧的 `luci-app-usb-printer` 和 `p910nd` 不要同时启用，前者会在每次 USB 重新枚举后另起一个 `p910nd` 抢端口。
- 在 Chrome 里用电脑驱动打印网页或 PDF 时，缩放选 **"适合可打印区域"**。"适合纸张大小"会忽略打印机约 4.23 mm 的硬边距，表格边线会被裁掉。
- HP 驱动新装后可能只能手动双面，用 [`windows-printer/`](windows-printer/README.zh-CN.md) 里的脚本可以修复。

## 测试

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py     # 网页打印与扫描：模拟 eSCL + IPP 2.0 服务 + Playwright（Edge），19 个场景
cd desktop-client && cargo test                  # 桌面客户端
```

## 许可证

[MIT](LICENSE)。

HP 驱动不在本仓库内，版权归 HP 所有。HP 和 LaserJet 是 HP Inc. 的商标，本项目与 HP 没有关联。
