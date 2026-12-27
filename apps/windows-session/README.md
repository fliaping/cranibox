# CraniBox Windows 会话恢复服务（预览）

适用于 x64 Windows。它在开机后等待登录、解锁和会话重新连接，延迟数秒请求 Windows 运行该账户原有的 CraniBox 恢复任务。每次事件最多请求三次，计划任务会忽略重复启动。登录前不会创建桌面，也不处理 Windows 密码、UAC 或锁屏输入。它不需要飞牛或独立的 TailRemote 安装。

## 本机安装

1. 用需要自动恢复的 Windows 账户安装 CraniBox。打开托盘菜单，启用「登录后自动恢复」。
2. 校验 ZIP 的 SHA-256 并解压到新目录。用同一账户以管理员身份打开 64 位 Windows PowerShell，进入解压目录。若使用其他管理员账户提权，会话任务将不匹配。
3. 运行下面的命令。若系统执行策略阻止脚本，保留当前策略，使用已获组织批准的签名部署流程。

~~~powershell
.\SessionService.ps1 -Action Status
.\SessionService.ps1 -Action Install
.\SessionService.ps1 -Action Status
~~~

服务使用 LocalService 身份，文件安装在 Program Files，专属服务 SID 仅对上述用户的计划任务取得读和运行权限。服务没有网络入口、远程命令、用户密钥或登录凭据。状态中的 Running 表示服务正在运行。请在正常登录、解锁或重新连接后验证托盘、设备在线状态和视频画面。

## 卸载或更新服务

先在同一管理员 PowerShell 中运行以下命令，再关闭托盘中的自动恢复或卸载客户端。服务与桌面应用分别更新，升级服务时先移除旧服务。如果关闭后又重新创建了计划任务，需要重新安装服务以刷新任务权限。

~~~powershell
.\SessionService.ps1 -Action Remove
~~~

在仓库根目录使用 cargo build --locked -p cranibox-session --release --target x86_64-pc-windows-msvc 构建程序，再运行 python3 apps/windows-session/package.py <版本号> 生成 ZIP。仓库内的安装模板不能直接安装。
