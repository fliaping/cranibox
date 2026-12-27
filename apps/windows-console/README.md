# CraniBox Windows Console

可选的 x64 Windows 无人值守桌面组件。使用 TailRemote [v2.5.1 的 Windows 服务生命周期](https://github.com/LewisOrton/tailremote/blob/v2.5.1/windows/host/Service.cpp)，内置采集、WebRTC 和查看器。它与用户托盘应用各自配对，分别安装和卸载。无需另装 TailRemote、接入虚拟机管理平台或先建立 RDP 连接。普通用户节点和旧的 CraniBox Session Recovery 仍只服务于用户会话。

## 安装和撤销

1. 在目标 Windows 上核对安装包的 SHA-256。运行 CraniBox Console 安装器，阅读控制台访问范围，按系统提示由本机管理员授权。安装器不接受静默安装。
2. 在准备长期使用的查看设备上打开 CraniBox 添加设备页面，粘贴安装窗口显示的一次性邀请。邀请有效期为 15 分钟。仅当双方验证码相同且查看端可信时，在 Windows 配对窗口输入 ALLOW 并回车，在查看端确认。此授权允许查看和操控控制台，包括锁屏和随后登录的其他用户的桌面。请勿在多人共用的机器上随意授权。
3. 在查看端打开名称以 Windows Console 结尾的设备，选择远程桌面。第一次安装只允许一台查看设备。不授予终端、命令、文件、Agent、浏览器或远程更新权限。控制台通道不提供音频、剪贴板、文件拖放或显示驱动管理。
4. 需要撤销时，在 Windows「已安装的应用」中卸载 CraniBox Windows Console，服务、独立身份和配对记录会一并移除。然后在查看端移除旧设备。更换查看端或升级此预览组件时，卸载后再安装并配对。卸载普通 CraniBox 或在普通节点中关闭桌面共享不会撤销此独立服务。

## 实机验收

- 安装后先确认 Windows 服务 CraniBoxConsole 自动启动且处于运行状态。安装器等待的 console.ready 仅说明宿主已经绑定了网络端点。联网受系统防火墙、局域网和 iroh 中继可达性影响。登录前需要可用网络及 Windows 可枚举的控制台显示输出。
- 在可以安全重启时重启 Windows。保持无人登录，不打开 RDP。查看端重新连接 Windows Console，检查是否显示实时登录界面，验证鼠标定位和键盘输入，由授权用户正常完成 Windows 登录。继续验证画面、锁屏再连、注销再连和二次重启。
- Windows 登录界面受系统策略和显示驱动约束。组件不会保存 Windows 口令、启用自动登录、代发安全注意序列，或修改防火墙和 Ctrl+Alt+Del 策略。若组织要求物理安全注意序列，远程登录可能无法继续。固件、BitLocker 启动前认证和没有可用控制台输出的机器不在此组件覆盖范围内。
- 登录界面出错时请区分服务停止、网络离线、无法枚举显示器、能协商但无视频帧等情况。服务子进程异常退出时可在 Windows 应用程序事件日志中查找 CraniBoxConsole。不要发送邀请、口令或包含登录信息的画面。

## 构建与边界

在仓库根目录按 Windows 原生构建要求准备 MSVC、CMake 和 mbedTLS。设置 TAILRTC_MBEDTLS_PREFIX，运行以下命令。

~~~sh
cargo build --locked --release --target x86_64-pc-windows-msvc -p cranibox-console
makensis -DVERSION=1.2.2-dev.389 apps/windows-console/console.nsi
cargo test --locked -p cranibox-node --lib peer::server::console
cargo test --locked -p cranibox-node --lib pair_then_reopen -- --ignored
~~~

最后一个用例需要局域网或可用中继，验证标准客户端单向配对、服务端网络重建和原配对重连。它不启动 Windows 服务或采集真实登录画面。

安装目录固定在 Program Files，程序和 state 仅限管理员与系统访问。服务与活动控制台宿主按上游方案以 LocalSystem 运行。宿主只接受安装时固定的查看端密钥和端到端加密请求。独立的路由表只挂载设备信息、桌面页面和活动媒体端口，不启动用户应用或本机 HTTP 监听器。单独的服务身份不加入用户设备名册。安装器和服务都需要作为高权限软件审查，开发包未经 Authenticode 签名。
