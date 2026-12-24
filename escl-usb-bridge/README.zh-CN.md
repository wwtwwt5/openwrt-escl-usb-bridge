# escl-usb-bridge

[English](README.md) | 简体中文

把 USB 接在 OpenWrt 路由器上的 HP 多功能一体机的 **IPP 2.0 打印** 与 **eSCL（AirScan）扫描** 服务同时共享到局域网。打印机固件在 USB IPP 通道上本身就运行着与网口版完全一致的打印和扫描服务，本程序只负责把局域网的 HTTP/IPP/eSCL 请求安全地流式转过去，不需要 CUPS、SANE、hpaio，也不需要 HP 闭源插件。

- 网页打印与扫描合一页：`http://<路由器IP>:8090/`（默认打开「打印」页；`#scan` 直达「扫描」页）
- 标准 IPP / AirPrint / Mopria 接口：`http://<路由器IP>:631/ipp/print`（同时兼容 `:8090/ipp/print`），通过 Avahi（`_ipp._tcp` + `_universal._sub._ipp._tcp` + `_print._sub._ipp._tcp`）及内置单播 mDNS AirPrint 响应器自动发现
- 标准 eSCL 扫描接口：`http://<路由器IP>:8090/eSCL/`，通过 mDNS（`_uscan._tcp`）自动发现

## 原理

```
局域网电脑 / 手机 ──HTTP──▶ escl-usb-bridge ──USB 接口 5/6（IPP-over-USB）──▶ 打印机固件自带 IPP 2.0 打印 & eSCL 扫描
                           (:8090 / :631)                                         ▲
电脑传统 RAW 驱动 ──9100──▶ p910nd ───────────USB 接口 1（usblp，互不干扰）───────┤
网口其他客户端（如 HP Smart）───────────────────────── 打印机网口 ─────────────────┘
```

以实测的 HP LaserJet MFP M427fdw 为例，USB 口上有 7 个接口：

| 接口 | 用途 |
|---|---|
| 0 | HP SCAN（私有扫描协议，本程序不用） |
| 1 | 打印（内核 `usblp` 驱动，`p910nd` 9100 端口使用） |
| 2 | 传真 |
| 3、4 | LEDM（HP 的设备管理接口） |
| 5、6 | IPP（HTTP over USB 通道） |

接口 5、6 是 HTTP over USB 通道。打印机固件在这两个接口上提供的 IPP 2.0 打印和 eSCL 扫描服务，与网口版本完全相同。本程序按接口类型自动选通道，不写死接口号，支持两种接口：

- HP 私有 IPP 通道：类/子类/协议为 `ff/09/01`
- 标准 IPP-USB：`07/01/04`

**设计要点**

- **按次租用 USB：** 只在一次 HTTP 请求期间打开设备、认领一个 IPP 接口，请求结束马上释放。空闲时对 USB 没有任何占用。
- **9100 端口彻底隔离：** 已绑定内核驱动的接口（打印接口 1 上的 `usblp`）一律不碰，绝不做设备级 USB Reset，`p910nd`（9100 端口）全程不受影响。
- **固件统一排队：** 打印和扫描任务由打印机固件统一排队仲裁。本服务（接口 5/6）、`p910nd`（接口 1）和网口客户端（HP Smart）是平等客户端。
- **零落盘流式转发：** 大打印文档采用固定 ~128 KB 内存管道流式转发（16 KB 512 字节对齐 USB 聚合写入 + 64 KB HTTP chunk 合并，支持 `Content-Length`、`Transfer-Encoding: chunked` 与 `Expect: 100-continue`，流式上限 512 MB），**0 字节写入路由器 `/overlay` 或 `/tmp`**（空闲常驻内存 < 0.2 MB）。
- **并发保护：** 对大打印上传（`Print-Job` / `Send-Document` / `>64 KB`）做单并发串行锁，永远至少留出 1 条 USB 通道给状态轮询和扫描业务。
- **安全白名单：** `/ipp/print` 仅放行打印、查询与取消类操作（`Print-Job`、`Validate-Job`、`Create-Job`、`Send-Document`、`Cancel-Job`、`Get-Job-Attributes`、`Get-Jobs`、`Get-Printer-Attributes`），明确拦截 `Print-URI`、`Send-URI` 及所有管理类操作（返回 `403`），非 `application/ipp` 返回 `415`，且绝不暴露打印机自带的管理网页。
- **USB 重新枚举自恢复：** 每次请求都通过 sysfs 重新查找设备。打印机休眠唤醒重新枚举（设备号变化）不需要重启服务。

## 网页打印与扫描页

`files/www/index.html` 是纯前端单文件，不依赖任何外部资源，路由器断外网也能正常使用。

- **打印（默认页）：**
  - 页面任意位置拖拽文件，或直接 `Ctrl+V` 粘贴截图。
  - **PDF 直打：** 原生经 IPP `application/pdf`（`Create-Job` + `Send-Document`，最大 75 MB）直通，支持份数、自动双面（长边/短边）、纸盒选择、缩放适配、方向与页码范围，带实时上传进度条、任务状态轮询与中途取消；上传前拦截加密 PDF 与超限文件。
  - **多图排版打印：** 支持 `JPG` / `PNG` / `WebP` / `BMP`，缩略图预览支持 90° 旋转、排序与移除，浏览器端自动 EXIF 纠偏、转黑白灰度并合成多页 A4 PDF（天然支持自动双面）。
  - 顶部统一状态栏实时显示纸盒就绪状态与碳粉余量。
- **扫描（`#scan`）与一键复印：**
  - 来源（玻璃板、进纸器单面/双面）、彩色/灰度、A4/Letter，分辨率按打印机上报能力列出。
  - **逐页传输：** 逐页获取 JPEG、扫一页显示一页，PDF 模式由浏览器本地合成，彻底规避大文件传输中断丢页。
  - **继续扫描、整理合并与复印：** 卡纸或取消后保留已扫页继续补扫，支持删除单页、全部合成一个 PDF，或直接点击「**打印这份**」送入打印队列。
  - 点击「清空」或关闭页面时自动通过 `URL.revokeObjectURL` 释放浏览器内存。

## 文件

| 路由器上的路径 | 来源 | 说明 |
|---|---|---|
| `/usr/sbin/escl-usb-bridge` | `src/escl-usb-bridge.c` | 主程序 v1.1.0，静态编译（musl），约 118 KB |
| `/etc/init.d/escl-usb-bridge` | `files/escl-usb-bridge.init` | procd 启动脚本，START=96，崩溃后自动重启 |
| `/etc/config/escl-usb-bridge` | `files/escl-usb-bridge.config` | uci 配置，升级安装时保留原有配置 |
| `/usr/share/escl-usb-bridge/index.html` | `files/www/index.html` | 网页打印与扫描合一页 |
| `/etc/avahi/services/escl-usb-scanner.service` | 启动脚本生成 | mDNS 扫描发布（`_uscan._tcp`），服务停止时删除 |
| `/etc/avahi/services/escl-usb-printer.service` | 启动脚本生成 | mDNS 打印发布（`_ipp._tcp` + `_universal._sub._ipp._tcp` + `_print._sub._ipp._tcp`），关闭或停止时删除 |

安装脚本会把程序、启动脚本和网页目录加入 `/etc/sysupgrade.conf`（`/etc/config` 本来就会保留），升级固件时勾选保留配置即可无损保留。Avahi XML 文件每次启动都会先用 `cmp -s` 比对，内容无变化时不写闪存。

## 编译、安装、卸载

编译需要 [zig](https://ziglang.org/download/) 0.14，Windows、Linux、macOS 均可交叉编译：

```sh
sh build.sh                                    # zig 在 PATH 里，默认编译 aarch64
ZIG=/path/to/zig sh build.sh                   # 指定 zig 的路径
TARGET=mipsel-linux-musl sh build.sh           # 其他路由器 CPU：arm-linux-musleabihf、x86_64-linux-musl 等
```

产物在 `build/pkg/`，把目录下所有文件传到路由器（比如 `/tmp/eub-pkg/`），执行：

```sh
sh /tmp/eub-pkg/install.sh          # 安装或升级，会设置开机自启并启动服务
sh /tmp/eub-pkg/uninstall.sh        # 卸载；加 --purge 会连配置一起删除
```

路由器需要满足：

- 有 USB 口并加载 USB 驱动（OpenWrt 默认带 `kmod-usb-core`）。
- 需要标准 mDNS 自动发现时安装 `avahi-daemon`（`avahi-dbus-daemon` 或 `avahi-nodbus-daemon` 均可）。

本程序不依赖 libusb，直接使用内核的 `usbdevfs`。

## 配置

```sh
uci show escl-usb-bridge
uci set escl-usb-bridge.main.ipp_mdns='0'; uci commit escl-usb-bridge   # 仅保留网页打印，关闭手机 mDNS 广播
/etc/init.d/escl-usb-bridge restart
```

| 选项 | 默认值 | 说明 |
|---|---|---|
| `enabled` | `1` | 设为 `0` 时不启动，并撤销所有 mDNS 发布 |
| `interface` | `lan` | 监听该接口的 IPv4 地址（及绑定接口的 IPv6）；地址变化时自动重载 |
| `port` | `8090` | 网页、eSCL 与 `/ipp/print` 主端口 |
| `ipp_enabled` | `1` | 设为 `0` 时关闭 `/ipp/print` 转发（仅保留扫描功能） |
| `ipp_port` | `631` | 标准 IPP / AirPrint 专用端口（设为 `0` 则复用 `port`） |
| `ipp_mdns` | `1` | 设为 `0` 时关闭 `_ipp._tcp` Avahi 及单播 AirPrint 发现，不影响网页打印 |
| `name` | `HP M427fdw Scanner (USB)` | mDNS 显示的扫描仪名称，不能包含 `& < >` |
| `print_name` | `HP M427fdw Printer (AirPrint)` | AirPrint / Mopria / mDNS 显示的打印机名称，不能包含 `& < >` |
| `model` | `HP LaserJet MFP M427fdw` | 写进 mDNS TXT 记录 |
| `uuid` | 空 | 可选，填打印机 `ScannerCapabilities` / IPP 上报的 UUID，写进 mDNS TXT 记录 |
| `usb_id` | `03f0:5a2a` | 打印机 `vid:pid`；留空则使用第一个带 IPP-over-USB 接口的设备 |
| `debug` | `0` | 设为 `1` 时记录常规状态查询与单播 mDNS 应答日志 |

换成其他型号的打印机时，改 `usb_id`、`name`、`print_name` 和 `model` 即可。

## 日志与排错

```sh
logread -e escl-usb-bridge          # 每个请求一行：来源 IP、方法/IPP 操作与文档格式、状态码、字节数、耗时、使用的接口
/etc/init.d/escl-usb-bridge status
curl http://<路由器IP>:8090/eSCL/ScannerStatus
```

- **返回 `503 printer not connected`：** 打印机没开机、USB 没插好，或者正在重新枚举，稍等几秒会自动恢复。
- **网页提示"扫描仪正忙"或"打印机正忙"：** 打印机正在执行别的客户端的任务，这是打印机固件本身的排队行为。
- **日志偶尔出现 `discarded N stale bytes`：** 上一次交换异常中断，本服务清理了 USB 管道里的残留数据，属于正常的自我恢复。
- **iPhone 搜不到隔空打印机：** 确认 `ipp_mdns='1'`、手机在同一局域网且关闭代理/VPN，并在 `logread -e escl-usb-bridge` 里确认出现了 `mdns unicast AirPrint responder active`。

## 测试

需要 [uv](https://docs.astral.sh/uv/) 和本机 Microsoft Edge。在仓库根目录执行：

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py                                  # 离线：模拟 eSCL + IPP 2.0 + Playwright，19 个场景
uv run escl-usb-bridge/test/check_pdf_xref.py escl-usb-bridge/test/out/*.pdf  # 严格校验生成的 PDF xref 偏移
uv run escl-usb-bridge/test/mdns_browse.py                                    # 浏览 _uscan._tcp、_ipp._tcp 与 _universal._sub._ipp._tcp
uv run escl-usb-bridge/test/real_scan_test.py --base http://<路由器IP>:8090/  # 真机扫描测试
```

`web_page_test.py` 包含 19 个离线自动化用例（6 个打印/复印场景 + 13 个扫描回归场景），全部通过且 0 页面报错。

### 真机测试记录（HP LaserJet MFP M427fdw + ImmortalWrt 24.10.3，aarch64）

| 项目 | 结果 |
|---|---|
| 真实 IPP 2.0 能力探测（`/ipp/print`） | 原生支持 `application/pdf`（75 MB）、`image/urf`（`airprint-1.4`）、`application/PCLm`、`image/jpeg`、自动双面、页码范围、碳粉余量 |
| 2 页中文 A4 PDF 自动双面实测（`Create-Job` + `Send-Document`） | 322 ms 传输完成；中文与边距清晰，1 张纸正反两面 |
| IPP URI 改写与 chunked + `Expect: 100-continue` | `printer-uri-supported`、`printer-icons`、`job-uri` 均正确改写；分片 chunked 聚合后正常返回 `0x0000` |
| IPP 安全白名单拦截 | `Print-URI`、`Send-URI`、`Pause-Printer`、`Purge-Jobs` 返回 `403`；错误 Content-Type 返回 `415` |
| `Create-Job` → `Cancel-Job` + 9100 端口并发占用 | 占住 TCP 9100（`/dev/usb/lp0`）期间，接口 5/6 IPP 与 eSCL 均正常 `200`；`p910nd` 无任何报错 |
| iOS 隔空打印（AirPrint）真机发现与出纸 | 单播 mDNS 应答让 iPhone 直接搜到打印机，`Validate-Job` → `Create-Job` → `Send-Document` 实测出纸成功 |
| 73 MB AirPrint 任务后的存储与内存占用 | `/overlay` 与 `/tmp` 零临时文件写入；进程空闲常驻内存 `VmRSS = 184 KB` |
| 进纸器双面扫描（200 dpi 灰度 / 300 dpi 彩色）与玻璃板 PDF | 2 页 6–10 秒，1 页 PDF 11 秒，结束后马上回到 Idle |
| 40 个顺序 + 16 个并发扫描请求与 `kill -9` 恢复 | 全部 `200`；procd 5 秒内自动拉起 |
| 打印机 USB 反复重新枚举（2.5 天 37 次） | 服务无需重启，后续请求照常 |

开发中发现的四个坑，代码里已全部处理：

1. **零长度包（ZLP）：** 打印机在两段数据之间会连续返回大量 ZLP，只表示"暂时没有数据"而非响应结束，超时只按收到真实数据的时间计算。
2. **`usbfs` 驱动名：** 通过 `usbdevfs` 认领接口后，sysfs 里该接口的驱动会显示为 `usbfs`，它不算内核驱动，不能因此跳过该接口。
3. **分块 IPP 聚合与 16 KB 对齐写：** 打印机内置 IPP 解析器要求整个 IPP 属性头落在第一个 HTTP chunk 内（拆开会返回 `0x0400`），且海量 2–6 字节 chunk 帧短包会严重拖慢 USB 吞吐。本服务对首段聚合到 16 KB（`USB_CHUNK`，≤16 KB 自动转精确 `Content-Length`），并将后续数据合并为 64 KB chunk、打包成 16 KB 512 字节对齐的 USB Bulk 传输。
4. **Wi-Fi 丢弃下行 mDNS 组播导致 iOS 搜不到隔空打印：** Avahi 0.8 收到 iOS 带 RFC 6762 QU（`0x8001`）单播标志的查询仍只回组播包，而很多办公/家用 Wi-Fi 会丢弃下行给手机的组播帧。内置单播 mDNS 线程（`-M`）与 Avahi 共享监听 `224.0.0.251:5353`（`SO_REUSEADDR`），仅向远端查询者回复紧凑的纯 IPv4 单播 UDP 包（过滤本机和环回），避免与 Avahi 产生重名冲突。

## 尚未验证

- 与网口上的 HP Smart 高并发同时使用时的互斥与恢复。
- 路由器整机重启后的自动拉起（启动脚本按标准 procd 规范编写，尚未做整机断电重启实测）。
- 其他型号 HP 一体机（可先用 `tools/usbhttp-probe` 探测 USB 通道是否提供 IPP/eSCL，欢迎提 issue 反馈）。
