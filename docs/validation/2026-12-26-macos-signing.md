# macOS 固定签名升级验证

2026-12-26，在同一台 Apple Silicon Mac（macOS 27.2.1）的同一登录用户下，验证了 Cranibox 完整应用升级和再次重启后的权限状态。

## 测试过程

1. 构建两个版本，挂载并验证两个 DMG 中的应用。两份应用的标识均为 `com.cranibox.node`，签名证书均为 `Cranibox Local Signing`，程序 CDHash 不同。用各自的指定要求验证另一版本均通过，用相同要求验证临时签名的 dev.363 未通过。
2. 从 dev.364 的 DMG 安装到 `/Applications/Cranibox.app`。切换签名后两项权限起初均未授权。在系统设置中完成首次授权并重新打开应用。
3. 通过桌面外壳的 `install_app` 安装 dev.365，替换整个应用。确认运行时与外壳一起升级，再次重启。升级后仅查询权限，没有再次调用申请或重置接口。
4. 对照 dev.365 镜像，确认已安装的应用主程序与受管运行时均与镜像中的程序逐字节一致。用本机实时接口检查设备页、能力与权限页、设置向导，均无权限申请行或横幅。

## 检测记录

各行均读取本机 `GET /api/v1/app/capabilities`。表中每格依次为屏幕录制、辅助功能。

| 本地时间 | 版本与阶段 | TailRemote | Computer Use |
| --- | --- | --- | --- |
| 19:53:54 | dev.364 升级前 | granted / granted | granted / granted |
| 19:54:02 | dev.365 首次启动 | granted / granted | granted / granted |
| 19:54:22 | dev.365 运行时确认 | granted / granted | granted / granted |
| 19:54:34 | dev.365 再次重启 | granted / granted | granted / granted |

本次验证覆盖系统权限查询、提供者状态和授权界面。未在其他 Mac 上测试，也未进行远程输入或传输实际屏幕画面。
