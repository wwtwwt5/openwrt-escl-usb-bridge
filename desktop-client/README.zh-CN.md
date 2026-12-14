# desktop-client（实验性）

[English](README.md) | 简体中文

轻量的 Windows / macOS eSCL（AirScan）桌面扫描客户端，使用 Rust + egui 编写。功能：

- 进纸器连续扫描
- 实验性的强制双面请求
- 页面预览、排序和删除
- 导出多页 PDF

界面是浅色卡片式，参考了 macOS 的简洁风格，但不是原生 macOS 控件。

可以连接 [escl-usb-bridge](../escl-usb-bridge/README.zh-CN.md)，也可以连接任何不需要身份认证的 eSCL 服务。日常使用更推荐 escl-usb-bridge 自带的网页扫描页，它的功能更全，也不需要安装。

## 构建和运行

安装 Rust 工具链后，在本目录运行：

```sh
cargo run --release
cargo test            # 协议解析和 PDF 导出测试
```

产物：

- Windows：`target/release/hpscan.exe`，运行时没有控制台窗口
- macOS：`target/release/hpscan`

macOS 版必须在 macOS 上构建，目前没有签名、公证或安装包。

## 连接扫描仪

在地址栏输入完整的 eSCL 地址，比如 `http://192.168.1.1:8090/eSCL`，再点"连接设备"。

- 只支持不需要 HTTP 身份认证的 eSCL 服务。路由器后台的账号密码不是扫描接口的凭据，本程序不会使用或保存它们；地址里带用户名密码会被拒绝。
- HTTPS 使用正常的证书验证，没有跳过证书验证的选项。

把纸放进进纸器，选择"输稿器 · 单面"，点"开始扫描"。扫完后可以追加扫描、排序，再导出 PDF。页面只保存在内存里，关闭程序前一定要导出。

**强制双面（实验性）：** 选择"输稿器 · 强制双面"时，程序会先弹出警告让你确认，然后发送 `scan:Duplex=true`。如果扫描服务只报告了 `AdfSimplexInputCaps`，就不能保证正反两面都会返回，可能失败，也可能只返回正面。请先用少量纸试扫并核对页数。

**HTTP 409 的处理：** `NextDocument` 返回 HTTP 409 时，程序会读取 `ScannerStatus`。只有同时满足下面三个条件，才把 409 当作正常结束；否则报告错误。

- 对应任务的状态是 `Completed`
- 原因是 `JobCompletedSuccessfully`
- 打印机记录的已完成页数不少于已收到的页数

## 当前限制

- 只验证过设备能力和进纸器装纸状态的只读接口，还没有用这个客户端在真实设备上发起过扫描任务。单面和双面的扫描结果都需要实测。
- 暂不支持：
  - 取消进行中的任务
  - 扫描仪自动发现
  - 身份认证
  - 灰度模式
  - 导出单页图片
  - macOS 签名安装包
- PDF 页面使用 RGB JPEG。程序可以读取 JPEG、PNG、TIFF 格式的页面，导出时统一转成 JPEG。
