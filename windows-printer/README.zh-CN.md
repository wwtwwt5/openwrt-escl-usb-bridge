# Windows 打印客户端安装脚本

[English](README.md) | 简体中文

适用场景：HP LaserJet MFP M427fdw（以及同系列的 M426f/M427f）通过 USB 接在路由器上，路由器用 p910nd 在 TCP 9100 上提供 RAW 打印。这个脚本在 Windows x64 电脑上把打印机装好，并修复 HP 驱动"只能手动双面"的问题。

**仓库里不包含 HP 驱动。** 驱动是 HP 的闭源软件，需要你自己从 HP 官网下载（见下文）。

## 准备驱动

1. 在 [HP 支持网站](https://support.hp.com/) 搜索 "HP LaserJet Pro MFP M426f-M427f"，下载 **PCL 6 Print Driver (no installer)**。这个脚本实测的是下面这个版本：

   ```text
   HP_LJ_Pro_MFP_M426f-M427f-PCL6_Print_Driver_no_Installer-19133_904-606_1_2.exe
   SHA256: 9eb7b6aa9dcde6445271182653a7815f9d651cf6fd9478913c5d1f61c9d570b4
   ```

2. 把 EXE 解压到本目录下的 `driver\` 文件夹，解压后的根目录里应该有 `hpma5a2a_x64.inf`。可以用 7-Zip 解压，也可以运行 EXE，再把它解压出来的文件复制过来。
3. 脚本会按 `driver-manifest.json` 逐个校验这 59 个文件的 SHA256。版本不一致时脚本会停下，不会安装。

如果电脑上已经装过 `HP LaserJet Pro MFP M426f-M427f PCL 6` 驱动，可以跳过这一步。

## 安装

用管理员身份打开 **64 位 Windows PowerShell**，进入本目录：

```powershell
# 只读检查：驱动文件、网络、现有驱动和队列；不安装、不打印，也不需要管理员权限
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -CheckOnly

# 安装（地址换成你的路由器 IP）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1

# 自定义队列名称，或者驱动放在别的目录
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -PrinterName "办公室打印机" -DriverDir D:\hp-driver

# 安装后发送两页自动双面测试（消耗一张纸）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\Install-Printer.ps1 -Address 192.168.1.1 -TestDuplex
```

也可以右键 `Install.cmd`，选"以管理员身份运行"，然后按提示输入路由器 IP。

脚本做的事：

- 只安装驱动包里的 x64 打印 INF（`hpma5a2a_x64.inf`），不安装扫描相关的 INF。
- 创建 RAW 9100 端口 `HPM427_RAW_<IP>`，关闭 SNMP 状态检测。
- 新建的队列默认 A4、单面。
- 已有同名、同驱动的队列会复用。同名但驱动不同的队列不会被覆盖，脚本直接停下。
- 不修改默认打印机。队列里还有待打印任务时，脚本也会停下。
- 安装前把队列信息和 HP 驱动相关设置备份到 `%LOCALAPPDATA%\HP-M427-Printer\Backups\<时间戳>`。

运行环境：Windows x64、64 位 Windows PowerShell 5.1、Print Spooler 服务和 PrintManagement 模块。不支持 macOS、Windows ARM64 和 32 位系统。这是 HP 2019 年的驱动，较新的 Windows 安全策略可能会拒绝安装。

## 为什么要改双面器设置

这台打印机实测支持自动双面。但 HP 驱动新装后可能把 `InstallableOptions` 里的 `DuplexUnit` 设成 0，这时打印对话框里只能选手动双面。只勾选双面打印，或者只写入 `DuplexUnit=1`，都不够。脚本做了下面这些：

1. 通过 Windows 的 `SetPrinterDataEx` API，把 `PrinterDriverData/InstallableOptions` 里的 `DuplexUnit=0` 改成 `DuplexUnit=1`，其他选项保持不变。
2. 通过 `DeletePrinterDataEx` 删掉这个队列的 `CachedUpdfData`，让 HP 驱动重建能力缓存。
3. 重新读取 `PrintCapabilitiesXML`，确认驱动报告的是自动双面（`psk:Automatic`）之后才输出成功。

如果应用里仍然显示手动双面，把应用关掉再重新打开。

## 打印注意事项

- **在 Chrome 里打印网页或 PDF 时，缩放请选"适合可打印区域"，不要选"适合纸张大小"。** 后者会把内容缩放到整张 210×297 mm 的纸上，忽略打印机四周约 4.23 mm 的硬边距，表格边线之类的内容会被裁掉。先下载 PDF 再用其他阅读器打印则不受影响。
- 路由器上只能有一个程序占用 9100 端口。不要同时启用 `luci-app-usb-printer` 这类旧的打印服务和 p910nd，否则 USB 重新枚举后可能会被另一个程序抢走端口。

## 常见问题

- **9100 端口连不上：** 检查路由器 IP 是否变了、USB 线有没有接好，以及 p910nd 绑定的是不是路由器当前的地址（`uci show p910nd`）。
- **驱动安装失败：** 记下原始错误，再检查管理员权限、系统架构和 Windows 驱动策略。
- **队列清空了但没出纸：** 看打印机面板，检查是否缺纸、纸张尺寸是否不符。任务提交成功不代表纸已经打出来。

## 作为 AI 助手的 skill 使用

`SKILL.md` 是给支持 Agent Skills 的 AI 助手读的说明。把整个目录（包括 `scripts`、`driver-manifest.json` 和你自己下载的 `driver\`）复制到助手的 skills 目录，就可以让助手代为安装和排查。
