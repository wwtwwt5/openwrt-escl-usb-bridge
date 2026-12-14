---
name: hp-m427-print-server
description: 在 Windows x64 上安装通过路由器 p910nd/RAW 9100 共享的 HP LaserJet MFP M427fdw（M426f/M427f 系列），配置 HP PCL 6 驱动、端口和自动双面器，诊断手动双面误识别。用户要求在电脑上安装这台网络共享的打印机、连接路由器上的 USB 打印机或修复自动双面时使用。
compatibility: Windows x64、64位 Windows PowerShell 5.1、PrintManagement 模块；安装需要管理员权限及到打印服务器 TCP 9100 的连接。HP 驱动需用户自行下载到 driver 目录；不适用于 macOS/ARM64。
---

# 安装路由器共享的 HP M427fdw 打印机

## 默认配置

- 打印服务器：路由器 IP（必须由用户提供），TCP **RAW 9100**，关闭 Windows 端口 SNMP 状态检测。
- 默认队列名称：`HP LaserJet MFP M427fdw`，用户可以用 `-PrinterName` 指定别的名称。
- 驱动准确名称：`HP LaserJet Pro MFP M426f-M427f PCL 6`。
- A4；新队列默认单面。硬件支持自动双面，在应用里选择长边或短边双面。

没有路由器 IP 时先问用户。只安装客户端不需要路由器密码，不要索取或保存任何路由器凭据。

## 执行顺序

1. 告诉用户将使用这个 skill，并读取 `README.md`。所有相对路径都以本 skill 目录为准。
2. 确认驱动：
   - 如果 `driver\hpma5a2a_x64.inf` 不存在，并且电脑上也没有装这个驱动，就引导用户按 README 从 HP 官网下载驱动包，解压到 `driver\`。
   - 不要从第三方网站下载驱动。
3. 使用 64 位 Windows PowerShell，先运行只读检查。它会检查驱动文件、驱动、TCP 端口和现有队列：

   ```powershell
   powershell.exe -NoProfile -ExecutionPolicy Bypass -File "<skill目录>\scripts\Install-Printer.ps1" -Address "<路由器IP>" -CheckOnly
   ```

4. 如果 9100 端口不通，先检查地址、接线和路由器服务，不要只换驱动。端口通了以后，在管理员 PowerShell 中运行：

   ```powershell
   powershell.exe -NoProfile -ExecutionPolicy Bypass -File "<skill目录>\scripts\Install-Printer.ps1" -Address "<路由器IP>"
   ```

   - 也可以让用户右键 `Install.cmd`，选"以管理员身份运行"。
   - 需要权限时，向用户说明安装驱动需要管理员权限。
   - 不要修改系统全局的执行策略，也不要绕过驱动签名检查。
5. 脚本只安装 `hpma5a2a_x64.inf` 打印驱动。不要批量安装目录下所有的 INF，也不要安装扫描功能。如果 HP 的安装过程要求接受许可，或者被系统策略阻止，把提示原样告诉用户，不能说已经装好了。
6. 遇到下面的情况，脚本会停下：
   - 同名队列用的是别的驱动：先调查原因，不能删除其他打印机。
   - 队列里有待打印的任务。

   重新运行时会复用相同的队列和专用端口。脚本不修改默认打印机。
7. 核对结果中的驱动、IP、9100 端口和自动双面状态。用户要求试打时，加 `-TestDuplex` 发送两页测试，正常结果是一张纸打印正反两面，不需要重新进纸。实际出纸结果必须由用户确认，队列清空不能证明纸已经打出来。

## 自动双面修复

HP 驱动新装后，`CanDuplex` 可能是 True，但 HP 能力 XML 里的 `DuplexMode` 实际是 `psk:Manual`，驱动配置 `InstallableOptions` 里是 `DuplexUnit=0`。脚本的处理：

- 把原配置备份到 `%LOCALAPPDATA%\HP-M427-Printer\Backups\<时间戳>`。
- 通过 Windows `SetPrinterDataEx` API，把 `DuplexUnit=0` 改成 `DuplexUnit=1`，其他选项保持不变。
- 通过 `DeletePrinterDataEx` 删除这个队列的 `CachedUpdfData`，让 HP 驱动重建能力缓存。
- 重新查询 `PrintCapabilitiesXML`，确认是自动双面。只写入 `DuplexUnit=1`，或者只设置 `TwoSidedLongEdge`，都不足以完成修复。

不要删除其他注册表数据，不要重启电脑或全局打印后台服务，也不要把这个 HP 专用设置套用到其他型号的驱动上。应用里仍然显示手动双面时，先关掉应用再重新打开。

## 打印内容被裁切

用户反映打印预览是 A4，但表格边缘没打出来时：

- 如果是在 Chrome 里打印，让用户把缩放改成"适合可打印区域"。"适合纸张大小"会忽略打印机约 4.23 mm 的硬边距。
- 这不是路由器或驱动的问题，不要因此重装驱动。

## 端口不通时的路由器诊断

只有在用户授权检查路由器、并提供了当前的登录方式时才登录。不要内置凭据，SSH 主机密钥变化时不要忽略。常见检查：

- `uci show p910nd`：应该是 enabled=1、device=/dev/usb/lp0、port=0；`bind` 必须是路由器当前可用的地址。地址变了以后 p910nd 会启动失败。
- `ls -l /dev/usb/lp0`：确认 USB 打印机在线。权限应为 root:lp 0660，p910nd 用户属于 lp 组，不需要改成 root 运行。
- `netstat -lntp`：确认 9100 端口在监听，而且只有一个进程在监听。旧的 `usb_printer` 服务会另起一个 p910nd 抢端口。
- `logread`：查看 p910nd 是否启动失败，或者有没有权限错误。

建议在主路由器上给打印服务器保留固定 IP。
