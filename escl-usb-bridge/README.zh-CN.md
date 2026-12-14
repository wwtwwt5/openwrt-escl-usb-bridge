# escl-usb-bridge

[English](README.md) | 简体中文

把 USB 接在 OpenWrt 路由器上的 HP 多功能一体机的扫描功能共享到局域网。打印机固件里本来就有 eSCL（AirScan）扫描服务，本程序只负责把局域网的 HTTP 请求通过 USB 原样转给它。

- 网页扫描：`http://<路由器IP>:8090/`
- 标准 eSCL 接口：`http://<路由器IP>:8090/eSCL/`，通过 mDNS（`_uscan._tcp`）自动发现

## 原理

```
局域网电脑/手机 ──HTTP──▶ escl-usb-bridge ──USB（IPP-over-USB 接口）──▶ 打印机固件自带的 eSCL 服务
                        （路由器 :8090）                                    ▲
打印机网口上的其他客户端（比如 HP Smart）───────────────────────────────────┘
```

以实测的 HP LaserJet MFP M427fdw 为例，USB 口上有 7 个接口：

| 接口 | 用途 |
|---|---|
| 0 | HP SCAN（私有扫描协议，本程序不用） |
| 1 | 打印（内核 usblp 驱动，p910nd 使用） |
| 2 | 传真 |
| 3、4 | LEDM（HP 的设备管理接口） |
| 5、6 | IPP（HTTP over USB 通道） |

接口 5、6 是 HTTP over USB 通道。打印机固件在这两个接口上提供的 eSCL 扫描服务，和网口上的版本完全相同。本程序按接口类型自动选通道，不写死接口号，支持两种接口：

- HP 私有 IPP 通道：类/子类/协议为 `ff/09/01`
- 标准 IPP-USB：`07/01/04`

不需要 SANE、hpaio，也不需要 HP 闭源插件。

**设计要点**

- 只在一次 HTTP 请求期间打开设备、认领一个接口，请求结束马上释放。空闲时对 USB 没有任何占用。
- 扫描任务由打印机固件统一排队。本服务和网口上的其他客户端是平等的客户端，共用同一个任务队列，在 `/eSCL/ScannerStatus` 里能同时看到双方的任务。
- 任务完成，或者客户端中途离开，打印机都会自己释放扫描仪。实测客户端放弃后约 30 秒自动取消。传输过程中客户端断开时，本服务还会主动 `DELETE` 掉这个任务。
- 已绑定内核驱动的接口（打印接口上的 usblp）一律不碰，打印不受影响。
- 每次请求都通过 sysfs 重新查找设备。打印机睡眠唤醒时会断开 USB 重新枚举，设备号会变，这种情况不需要重启服务。
- 只转发 `/eSCL/...` 和打印机图标，打印机自带的管理网页不对外暴露。

## 网页扫描页

`files/www/index.html` 是纯前端页面，不依赖任何外部资源。

- **扫描参数：** 来源（玻璃板、进纸器单面、进纸器双面）、彩色或灰度、A4 或 Letter，分辨率按打印机上报的能力列出。
- **逐页传输：** 不管选 PDF 还是 JPEG，都向打印机逐页请求 JPEG，扫一页显示一页。选 PDF 时由浏览器把各页拼成 PDF。
  - 这样做的原因：打印机在 PDF 模式下会把整叠纸作为一个很大的 PDF 一次性返回。实测有客户端在接收到大约 10 MiB 时断开连接，浏览器报 `fetch failed`，前面扫好的页也全部丢失。
- **继续扫描：** 卡纸或中途取消后，已经收到的页会保留。点"继续扫描"，新扫的页接在上一份后面，最后合成一个 PDF。
- **整理和合并：** 每页可以单独删除。"全部合成一个 PDF"会把页面上所有批次合成一个文件。
- **结束原因：** 说明任务是怎么结束的，比如在打印机面板上取消、进纸器卡纸，或者打印机记录的页数比收到的多。
- **防误操作：** 扫描进行中关闭页面会弹出提醒。

## 文件

| 路由器上的路径 | 来源 | 说明 |
|---|---|---|
| `/usr/sbin/escl-usb-bridge` | `src/escl-usb-bridge.c` | 主程序，静态编译（musl），约 100 KB |
| `/etc/init.d/escl-usb-bridge` | `files/escl-usb-bridge.init` | procd 启动脚本，START=96，崩溃后自动重启 |
| `/etc/config/escl-usb-bridge` | `files/escl-usb-bridge.config` | uci 配置，升级安装时保留原有配置 |
| `/usr/share/escl-usb-bridge/index.html` | `files/www/index.html` | 网页扫描页 |
| `/etc/avahi/services/escl-usb-scanner.service` | 启动脚本生成 | mDNS 发布，服务停止时删除 |

安装脚本会把程序、启动脚本和网页目录加入 `/etc/sysupgrade.conf`（`/etc/config` 本来就会保留），升级固件时如果选择保留配置，这些文件不会丢失。mDNS 发布文件每次启动时都会重新生成。如果升级后服务没有自动启动，执行一次 `/etc/init.d/escl-usb-bridge enable` 和 `/etc/init.d/escl-usb-bridge start`。

## 编译、安装、卸载

编译需要 [zig](https://ziglang.org/download/) 0.14，用它交叉编译成静态程序，Windows、Linux、macOS 上都能编译：

```sh
sh build.sh                                    # zig 在 PATH 里，默认编译 aarch64
ZIG=/path/to/zig sh build.sh                   # 指定 zig 的路径
TARGET=mipsel-linux-musl sh build.sh           # 其他路由器 CPU：arm-linux-musleabihf、x86_64-linux-musl 等
```

产物在 `build/pkg/`，里面包含程序、启动脚本、配置和网页。把这个目录下的所有文件传到路由器（比如 `/tmp/eub-pkg/`），然后执行：

```sh
sh /tmp/eub-pkg/install.sh          # 安装或升级，会设置开机自启并启动服务
sh /tmp/eub-pkg/uninstall.sh        # 卸载；加 --purge 会连配置一起删除
```

路由器需要满足：

- 有 USB 口，并且已经加载 USB 驱动（OpenWrt 默认就有 `kmod-usb-core`）。
- 想让电脑和手机自动发现扫描仪的话，还要安装 `avahi-daemon`（`avahi-dbus-daemon` 或 `avahi-nodbus-daemon` 都可以）。

本程序不依赖 libusb，直接使用内核的 usbdevfs。

## 配置

```sh
uci show escl-usb-bridge
uci set escl-usb-bridge.main.port='8090'; uci commit escl-usb-bridge   # 改完会自动重载
/etc/init.d/escl-usb-bridge restart
```

| 选项 | 默认值 | 说明 |
|---|---|---|
| `enabled` | `1` | 设为 0 时不启动，并撤销 mDNS 发布 |
| `interface` | `lan` | 只监听这个接口的 IPv4 地址；接口地址变化时自动重载 |
| `port` | `8090` | |
| `name` | `HP M427fdw Scanner (USB)` | 电脑上看到的扫描仪名字，不能包含 `& < >` |
| `model` | `HP LaserJet MFP M427fdw` | 写进 mDNS 的 TXT 记录 |
| `uuid` | 空 | 可选，填打印机 `ScannerCapabilities` 里的 `<scan:UUID>`，写进 mDNS TXT 记录 |
| `usb_id` | `03f0:5a2a` | 打印机的 vid:pid；留空则使用第一个带 IPP-over-USB 接口的设备 |
| `debug` | `0` | 设为 1 时把每个状态查询也记进日志 |

换成其他型号的打印机时，改 `usb_id`、`name` 和 `model` 即可。

## 日志与排错

```sh
logread -e escl-usb-bridge          # 每个请求一行：来源 IP、方法、路径、状态码、字节数、耗时、使用的接口
/etc/init.d/escl-usb-bridge status
curl http://<路由器IP>:8090/eSCL/ScannerStatus
```

- **返回 `503 printer not connected`：** 打印机没开机、USB 没插好，或者正在重新枚举，稍等几秒会自动恢复。
- **网页提示"扫描仪正忙"：** 打印机正在执行别的客户端的扫描任务，这是打印机本身的排队行为。
- **日志里偶尔出现 `discarded N stale bytes`：** 上一次交换异常中断，本服务清理了管道里残留的数据，属于正常的自我恢复。
- **日志里出现 `client went away during ...`：** 客户端在传输途中断开了。如果总是在差不多的大小上断开，检查客户端一侧是否有大小限制，比如代理、安全软件或浏览器插件。

## 测试

需要 [uv](https://docs.astral.sh/uv/) 和本机安装的 Microsoft Edge。在仓库根目录执行：

```sh
uv sync
uv run escl-usb-bridge/test/web_page_test.py              # 离线：模拟 eSCL 服务 + Playwright 驱动 Edge
uv run escl-usb-bridge/test/check_pdf_xref.py escl-usb-bridge/test/out/*.pdf   # 严格检查生成的 PDF 的 xref 偏移
uv run escl-usb-bridge/test/real_scan_test.py --base http://<路由器IP>:8090/   # 真机：要先在打印机上放好纸
```

`web_page_test.py` 用合成的 A4 测试页（彩色 300 dpi、灰度 200 dpi）跑 13 个场景，全部通过：

- 多页 PDF
- 灰度扫描以 410 结束
- JPEG 模式
- 传输中途断开
- 在打印机面板上取消
- 进纸器卡纸
- 打印机记录的页数比收到的多
- 用户取消
- 玻璃板单页
- 卡纸后继续扫描
- 删除单页
- 全部合成一个 PDF
- 继续扫描时 JPEG 编号连续

### 真机测试记录（HP LaserJet MFP M427fdw + ImmortalWrt 24.10.3，aarch64）

| 项目 | 结果 |
|---|---|
| 进纸器双面，200 dpi 灰度 JPEG | 2 页，6 秒，结束后马上回到 Idle |
| 进纸器双面，300 dpi 彩色 JPEG | 2 页，10 秒，三通道彩色 |
| 玻璃板，300 dpi 彩色 JPEG | 红色印章颜色还原正常 |
| 玻璃板，200 dpi 彩色 PDF（经本服务端到端） | 1 页 PDF 1.4，11 秒 |
| 客户端限速接收、2 秒后断开 | USB 一侧 0.3 秒就传完，扫描仪马上回到 Idle |
| 40 个顺序请求 + 16 个并发请求 | 全部 200 |
| `kill -9` 进程 | procd 在 5 秒内自动拉起 |
| mDNS 自动发现 | 局域网能看到 `_uscan._tcp`，TXT 记录正确 |
| 打印（p910nd，9100 端口） | 全程不受影响 |
| 打印机 USB 反复重新枚举（2.5 天 37 次） | 服务不用重启，之后的请求照常 |

开发中发现的两个坑，代码里已经处理：

1. 打印机在两段数据之间会连续返回大量零长度包（ZLP）。它们只表示"暂时没有数据"，不表示"响应结束"。所以超时只按收到真实数据的时间计算。
2. 程序通过 usbdevfs 认领接口后，sysfs 里这个接口的驱动会显示为 `usbfs`。`usbfs` 不算内核驱动，不能因此跳过这个接口。

## 尚未验证

- 和网口上的 HP Smart 同时使用：一边在扫时，另一边应该收到"忙"，扫完马上恢复。
- Windows 能否通过"添加扫描仪"自动发现并直接使用；macOS 的"图像捕捉"是否可用。
- 路由器整机重启后能否自动恢复。启动脚本按 procd 规范编写，但还没实际重启验证过。
- 其他型号的 HP 打印机。欢迎提 issue 反馈。可以先用 `tools/usbhttp-probe` 确认打印机的 USB 接口上有没有 eSCL。
