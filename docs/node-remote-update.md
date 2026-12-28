# 节点远程更新 / Remote node update

本文描述 1.2.2-dev.386 引入的节点直传和 1.2.2-dev.387 的重试处理。另见[平台验证](node-update-platform-trust.md)和[进程拆分评估](node-base-layer-split.md)。

## 从一台设备更新另一台

在设置的「通用」页选择在线的己方设备，或进入设备详情，点击「检查更新」。核对设备、版本及是否包含桌面应用，再提交更新。出现审批请求时，可以在发起设备上审核本次操作。重启期间节点会短暂离线。界面最多等待五分钟，超时后先重新读取状态，避免重复提交。

| 目标报告的状态 | 操作 |
| --- | --- |
| `runtime.can_update=false` | 查看 `runtime.reasons`，处理占用、未受管或平台限制后重新检查。 |
| `runtime.can_update=true` 且 `remote_full=true` | 控制中心请求同版本的运行时与桌面应用。两者都符合目标版本、运行时确认健康后才显示已更新。 |
| `remote_full` 缺失或为假 | 只提交运行时更新，保留旧外壳。显式要求 `--full` 时会报错。旧节点可先升级运行时，再检查完整更新能力。 |

### 已分享给另一台设备管理

在目标端打开「设备 → 管理方设备 → 权限 → 逐项设置 → 远程更新」，选择「询问」并保存。命令行可用 `cranibox access set <管理方节点 ID> update=ask`。单向配对需要已验证，桌面权限独立设置。旧版目标端需要先安装支持委派的版本，并用受管启动器启动。

管理方在设备概览或设置页检查版本并申请在线升级，也可以运行 `cranibox update check --node <目标节点 ID>`。每次安装由目标所有者批准，管理方可查看自己发起的任务。签名直传、强制安装和回滚仅供己方设备使用。关闭远程更新或重新配对会撤销委派。

## 三套实现的取舍

| 源码 | 可借鉴的机制 | CraniBox 的做法与差距 |
| --- | --- | --- |
| Magpie [交接监听端口](https://github.com/yetone/magpie/blob/ecd30368d01cd7da78875361f6ae367f103718f0/internal/handoff/handoff.go)、[远程分发](https://github.com/yetone/magpie/blob/ecd30368d01cd7da78875361f6ae367f103718f0/internal/gui/update_remote.go) | Unix 旧进程把监听套接字交给新进程，等对方开始服务并确认后再释放。目标可接收经过签名摘要校验的包，等空闲再重启。 | 远程请求在提交及激活前检查占用。忙时拒绝并提示重试，尚无排队和端口交接。监听端口交接也无法迁移已有的 WebRTC 编解码、ICE 或加密会话。 |
| OpenUU [macOS](https://github.com/onekb/OpenUU/blob/e613190198568fe32060816fa4a2f69fc84d6f12/apps/macos/Sources/OpenUUApp/Shared/AppUpdater.swift)、[Windows](https://github.com/onekb/OpenUU/blob/e613190198568fe32060816fa4a2f69fc84d6f12/apps/windows/OpenUUApp/Shared/AppUpdater.cs) | 并行探测镜像，下载失败切换，校验摘要后交给安装程序。 | 使用现有的有序 npm 源，增加单源超时和下载失败切源。无需测速流量，慢源仍可能拖延更新。 |
| Tailscale [远程触发](https://github.com/tailscale/tailscale/blob/b3c6c81757947c70eb17104a2c5403dfbf3580a5/feature/clientupdate/clientupdate.go#L251-L309)、[发布签名](https://github.com/tailscale/tailscale/blob/b3c6c81757947c70eb17104a2c5403dfbf3580a5/clientupdate/distsign/distsign.go) | 控制面读取是否启用、是否支持和启动状态。目标本机互斥安装，默认保护入站 SSH。离线根密钥为发布密钥背书。 | 己方设备经加密通道发起，目标判断能力、占用及授权并执行安装。`force` 不能跳过会话保护。在线更新与节点直传使用独立的 Ed25519 密钥，各自支持多个可信公钥。 |

## 授权和活动会话

- 目标核对节点 ID、已验证配对和端到端加密，并检查双方的 owner 名单成员身份或明确的单向更新委派。更新和回滚受目标的访问策略管控。通过其他设备签批更新时，只允许批准本次请求。界面匹配目标与审批编号，提交确切版本，避免等待确认期间通道标签移动。
- 远程应用更新前检查终端、远程命令、Computer Use 和桌面，下载结束再检查一次。回滚前也要检查。TailRemote 的信令记录可能比视频连接更长或更短，因此优先查询配置中回环地址的 `/api/status`，读不到有效连接数时回退到访问记录。检查与重启间仍有短暂竞态，当前不能保证会话无损。
- 从 1.2.2-dev.387 起，如果下载过程中有新会话接入，目标会在发布运行时目录前停止更新并清理临时目录。会话结束后可以重试同一份签名包。若旧版本已留下同名运行时目录，直传会拒绝覆盖，应选择更高版本。
- 常规更新接收版本或标签及选项，直传还会收到一份签名清单。请求方可指定预设来源，下载地址、包名、安装路径和安装程序由目标决定。目标用跨进程锁防止重复执行。审批被撤销时停止受管任务，已启动的外部安装程序有独立生命周期。

## 分发与完整性

自动模式默认依次使用 npmmirror 和 npmjs。也可在检查与安装时指定 npm 官方、国内 npm 镜像或 GitHub Releases。GitHub 按版本与平台匹配已发布附件，下载时校验 GitHub 提供的 SHA-256 摘要。目标可以配置逗号分隔的 `CRANIBOX_NPM_REGISTRY`，无需安装 Node.js。通道为 `latest`、`next` 和 `dev`。单次元数据请求超时 12 秒，远端版本检查使用更长的 RPC 等待时间。运行时和桌面包须在对应平台发布同一版本。只有本地 DMG 或 EXE 时，远程检查不会发现它。

自动模式下 npm 下载遇到 HTTP 或传输失败时，目标只接受同包名、同版本、同原始 `dist.integrity` 的其他来源。SHA-512 校验失败直接停止。1.3.1 起，客户端还会校验签名清单中的版本、包名和全部原生文件。GitHub 来源会按平台文件名校验清单中的 SHA-256。macOS 另检验应用签名及固定签名身份。

## 已签名的节点直传

两端都要运行带同一发布公钥的版本，具有双向、已验证的己方节点路由，并开启远程更新。旧版需要先通过原有受信安装方式升级一次。系统签名、发布签名和设备审批分别验证应用身份、发行内容和本次操作权限。

1. 发布机在自己的 `runtime/exports/<平台>/<版本>/` 目录准备 `release.json`、`runtime.tgz` 和可选的 `desktop.tgz`。复制整套文件到其他己方设备的同一路径，也能从那里分发。不要复制发布私钥。
2. 打开目标设备详情。若本机有匹配目标平台且版本更高的包，更新卡会显示「从本机直传」、大小及范围，无需访问 npm。发起方须运行在线节点，保持在线直到传输完成。旧版、发布公钥不匹配或没有新版本时不会显示该入口。
3. 目标验证本次审批、精确版本、平台和清单签名，通过原有加密通道向请求设备分块读取。每块最多 512 KiB，每个包最多 512 MiB。目标只接受已签名的大小和 SHA-512，失败直接终止，不改用网络镜像。校验通过后才解压并进入现有安装流程。
4. 直传禁止 `--force`，完整更新缺包会报错。当前仅覆盖 macOS Apple Silicon、Windows x64 和 glibc Linux x64。传输未完成时需重新发起，暂不支持续传。已落盘的同版本运行时不会被覆盖，需改用新的发布版本。

### 构建与校验

仅在受信任发布机运行初始化。默认私钥文件为 `~/.config/cranibox-release/release.pem`，可用 `CRANIBOX_RELEASE_KEY_FILE` 指定受保护的密钥文件。首次生成后应安全备份。运行时和桌面应用从 [release-keys.json](../crates/workspace-node/src/update/release-keys.json) 编译可信公钥。旧版正式客户端可先从 npm 或 GitHub 升级到 1.3.1。

用 `node scripts/release/direct.mjs public` 读取直传公钥。轮换时先在 peer 数组末尾加入新公钥，用旧私钥发布过渡版本。设备升级后再用新私钥签名，最后移除旧公钥。直传会检查具体包的签名者是否在目标信任列表中。首个公钥用于兼容旧版节点。在线分发使用独立的 distribution 数组，遵循同样的轮换顺序。

打包前检查目标平台、版本和文件来源。签名脚本接受已构建的原生运行时二进制和桌面应用，macOS 使用 .app，Windows 使用 NSIS 安装包，Linux 使用 AppImage。仅运行时用 `-` 代替桌面应用。以下命令在 Mac 发布机执行。

~~~sh
exports="$HOME/Library/Application Support/cranibox/runtime/exports"
node scripts/release/direct.mjs pack darwin-arm64 "$CRANIBOX_BUILD_VERSION" "$runtime" "$app" "$exports"
cranibox update verify-export darwin-arm64 "$CRANIBOX_BUILD_VERSION"
cranibox update apply "$CRANIBOX_BUILD_VERSION" --node "$target" --direct --full
~~~

两台设备均已通过 `verify-export` 时，可在开发机运行以下只读检查，按字节对比两套完整包，不调用安装器。

~~~sh
cargo run --locked -p cranibox-node --example export_roundtrip -- "$source" darwin-arm64 "$CRANIBOX_BUILD_VERSION"
~~~

## 现有架构

### 运行时目录

```
<data>/runtime/
  versions/<version>/       每个版本一个目录（解压后的 npm 平台包）
  current.json              指针：current / previous / state(pending|confirmed) / attempts / failed
  layout.lock               跨进程锁
```

- 更新 = 下载到 `<version>.staging`，校验，改名为 `<version>`，原子改写 `current.json`。
  永不覆盖正在运行的文件（Windows 禁止，且实验证明改名是可行的）。
- 受管运行时首次尝试启动时开始计时，健康确认期限为 120 秒。安装和等待系统服务重启的时间单独计算。
  后续重试共用同一期限，启动器发现超时或连续启动失败时可在本机自动回滚。强制重试成功并确认健康后会清除该版本的失败标记。
- 指针是 JSON，不用符号链接（Windows 需要权限）。

### 桌面应用

安装一次的外壳（Tauri：托盘、自启、窗口）只负责启动 `current` 指向的运行时，界面来自运行时提供的本地网页。
远程完整更新由目标的桌面外壳调用本机安装器。
无桌面服务器同样的目录布局，由 systemd / launchd / 任务计划启动一个很小的启动器。

### 本机与远程完整更新

运行时和桌面应用一起更新会重启整个 CraniBox。外壳落后时可以按当前运行时版本单独补齐外壳。

- **外壳声明能力：** 外壳启动运行时时传入 `CRANIBOX_SHELL_VERSION` 与 `CRANIBOX_SHELL_API`（当前为 1）。
  没有这两个变量的旧外壳视为 API 0，不能自我更新，需要手动安装一次新版桌面应用。
- **桌面应用包：** `@fliaping/cranibox-desktop-{darwin-arm64,darwin-x64,linux-x64-gnu,win32-x64}`，分别包含
  `app/Cranibox.app`、`app/Cranibox.AppImage` 与 `app/cranibox-setup.exe`，与运行时同版本发布。
- **顺序：** 先下载并校验桌面应用包（失败则什么都不改）→ 更新运行时 → 请外壳安装新应用 → 整体重启。
  外壳安装失败时运行时照常更新，并在状态里给出 `warning`。
- **各平台安装：** macOS 先 `codesign --verify --deep --strict` 并核对标识符（非临时签名时核对指定要求），
  复制到旁边再原子交换，保留 `.Cranibox.app.previous`。
- Windows 系统服务直接启动已校验的 NSIS 安装包。安装器在替换文件前请求停止服务，完成后重新启动服务。如果安装器提前退出或 90 秒内没有请求停服，服务会记录错误，更新器通过 `warning` 报告外壳安装失败并按原流程重启运行时。
- Windows 旧版用户级安装由 PowerShell 等待应用退出后安装并重启。缺少系统服务的 Program Files 安装和 Linux 的 `.deb` 安装仅支持更新运行时。Linux 桌面自更新支持 AppImage。

`full` 只适用于 `apply` 操作。仅当目标支持完整更新时才发送 `full: true`，避免旧节点因未知字段拒绝运行时更新。Windows 的受管安装使用 NSIS 的 `/S /UPDATE` 模式，避免更新时删除用户的会话恢复任务。

### 终端会话与进程拆分

终端会话现在通过独立 terminal host 跨更新存活：运行时退出并由 launcher 启动新版本时，
Shell、工作目录、会话名称和最近 256 KiB 输出由旧 host 保留，新节点通过认证的本地 IPC 重连。
更新清理会保留仍在运行的 host 所用的版本目录；host 的协议版本不兼容或无法启动时会告警并退回 Native，
也可用 `CRANIBOX_TERMINAL_HOST=0` 主动关闭此功能。

下述进程拆分属于原型，尚未接入生产节点。

- **底座**（极少变化，不随意重启）：对等网络连接、授权与身份、远程终端、远程桌面（VNC / Selkies / macOS 屏幕共享）、Computer Use 基础。
  它是兜底：需要输入密码或点击系统弹窗时，仍可通过终端和远程桌面完成。
- **上层**：任务、消息、项目同步、空间、模型代理、Agent、界面等。日常更新（包括开发构建）只重启上层，
  远程终端和桌面会话不断。
- 替换底座是单独的、更严格的流程：保留旧版本，新版本必须重新连上网络并确认，否则本机守护进程自动换回旧版。
- 先做“整体更新 + 自动回滚”，再按拆分评估的结果把底座独立出来。

### 底座与上层互相拉起、互相更新

两个进程各有自己的运行时目录和指针（`runtime/base/`、`runtime/upper/`，各自的 `current.json`），互为守护：

| | 谁来做 | 怎么做 |
| --- | --- | --- |
| 日常更新上层 | 上层自己请求，底座执行 | 底座下载、校验、切换上层指针，重启上层；上层在窗口期内确认，否则底座回滚并重启旧版 |
| 更新底座 | 上层执行 | 底座本身要被替换，不能自己当守护。由上层下载并校验新底座，切换底座指针，拉起新底座；新底座在窗口期内确认（网络已连上），否则上层把指针切回并拉起旧底座 |
| 一方异常退出 | 另一方拉起它 | 带退避和次数上限（沿用 `attempts` / `failed`），超限则回滚到上一个已确认版本 |
| 两方都不在 | 操作系统层 | 开机 / 登录项只启动底座（Tauri 外壳、systemd、launchd、任务计划都指向底座）；底座再启动上层 |

不变量（实现时必须保证，并用测试覆盖）：

1. **同一时刻只更新一方。** 更新底座时上层必须在线且已确认；更新上层时底座必须在线且已确认。守护方不在线就拒绝更新。
2. **执行者在更新期间不换。** 上层更新底座的过程中，上层本身不能被更新或重启；底座更新上层同理。
3. **回滚不依赖网络。** 旧版本已在本机，指针切换和拉起是本地操作。
4. **确认要有实质内容。** 底座的确认条件是网络已重新连上并能响应 mesh 请求；上层的确认条件是能通过底座的接口完成一次握手。
5. **互相拉起不能互相拖垮。** 重启有退避；失败版本记入 `failed`，不再被自动激活。
6. **上层只能通过底座的接口更新底座，且要求 owner 授权。** 远程发起的“更新底座”由底座验证授权后转交给上层执行，不是上层自行决定。
7. **更新底座会让会话中断。** 终端、桌面、Noise 会话要重新建立。因此底座更新是单独的、需要明确发起的操作，默认不随上层更新一起做。

原型验证（Linux、macOS、Windows 真机，见 [validation/2026-10-24-mutual-supervision](validation/2026-10-24-mutual-supervision/README.md)）：
互相拉起约 1.4–2 秒；双向更新、超时回滚、崩溃循环回滚都通过；两方同时被杀时确实无人能拉起，必须靠操作系统层。
**Windows 的限制：** 经节点 `exec` 启动的进程会在该次调用结束时被一并终止，即使使用了脱离作业的标志。
所以底座必须由开机项 / 外壳 / 服务管理器启动，而不是由节点 `exec` 启动；用系统服务（WMI）启动则全部通过。

仍需验证：开机项 / 计划任务 / launchd / systemd 对底座的拉起，Tauri 外壳启动底座时的作业环境，以及重启一方时对另一方已有网络、终端、桌面连接的影响。

## 平台信任（实验结论）

由节点自己用 HTTP 客户端下载并解压的文件，在 Windows 和 macOS 上都不会触发 SmartScreen / Gatekeeper 的“仍然运行”
（无 `Zone.Identifier`，无 `com.apple.quarantine`），真实的 v1.1.0 二进制也已验证。约束：

- 所有新代码由节点程序自己下载，不经过浏览器，不 `open` dmg，不让用户双击安装包。
- 替换用“改名后放入新文件”，不原地覆盖。
- macOS 在切换前运行 `codesign --verify`；arm64 二进制必须带签名。
- macOS 的授权（TCC）绑定签名身份：ad-hoc 签名的指定要求是文件哈希，更新后授权会失效。
  外壳保持固定证书签名；运行时二进制也应使用同一固定证书签名。
- Windows：Smart App Control 开启的机器会按签名与信誉静默拦截未签名程序，没有按钮可点。
  更新前读取其状态，开启则报告“需要签名”，不半途失败。

未验证的项目见 [node-update-platform-trust.md](node-update-platform-trust.md)。

## 协议（mesh）

```
GET  /api/v1/nodes/{node}/update?check=1         版本、build、平台、形态、可否自更新及原因、进行中的任务
POST /api/v1/nodes/{node}/update                 {spec: 版本或通道, force?, full?}   开始更新
GET  /api/v1/nodes/{node}/update/{id}            进度：resolving → downloading → verifying → staged → activated → done | failed | rolled_back
POST /api/v1/nodes/{node}/update/rollback
```

重启会断开连接，状态持久化在 `<data>/runtime/update-state.json`，节点回来后由发起方读取最终结果；
以节点返回目标运行版本和 `confirmed` 为准。完整更新还要核对外壳版本。

## 降级与版本

版本按 SemVer 比较；`1.2.0-dev.9 < 1.2.0-dev.17 < 1.2.0`。默认拒绝降级，显式 `force` 才允许。
普通运行时更新拒绝重复版本。完整更新可以修复相同版本的外壳。

## 管理入口

当前命令（省略 --node 时操作本机）：

~~~sh
cranibox update status --check
cranibox update check --node <device-id>
cranibox update apply dev --node <device-id>
cranibox update apply <published-version> --node <device-id> --full
cranibox update rollback --node <device-id>
cranibox update adopt
cranibox update launch
cranibox update service-unit
~~~

check 与 status --check 返回 latest / next / dev 标签；不存在的标签为 null。
远程查询由目标设备解析自己的平台包，registry 不可达只填 available_error，仍返回版本与运行时状态。
adopt 把当前程序接管为受管版本；之后必须经 update launch 重启，才可由正在运行的节点更新自身。
service-unit 只打印定义和安装命令，不写文件：Linux 为 systemd 用户 unit（Restart=always、
KillMode=control-group），macOS 为 launchd plist，Windows 为 schtasks /Create 命令。

本地界面复用 session cookie 与 CSRF，经以下 app API 调用：

~~~text
GET  /api/v1/app/update?node=<device-id|self>&check=1
POST /api/v1/app/update  {"node":"self","action":"apply","spec":"dev","force":false}
POST /api/v1/app/update  {"node":"<device-id>","action":"apply","spec":"1.2.0","full":true}
POST /api/v1/app/update  {"node":"self","action":"rollback"}
POST /api/v1/app/update  {"node":"self","action":"adopt"}
GET  /api/v1/app/update/<update-id>?node=<device-id|self>
~~~

node 可省略或为 self。GET 返回 node、self、version、runtime、status、available、available_error；
不带 check=1 时 available 为 null。apply 返回 202 和任务 id，随后后台下载、激活并请求启动器重启；
进度保存在磁盘上。rollback 返回 200 和状态；adopt 仅限本机，返回 adopted 与 needs_restart=true，
已接管时为 409。未受管的本机 apply 返回 409 并列出原因；远程操作经 Fleet 的 E2E mesh 通道，
拒绝或不可达映射为 502（保留目标错误），未知进度 id 为 404，远程 adopt 为 400。
CRANIBOX_APP_MOCK=1 提供相同路由的本机、受管远端与未受管远端 fixture；连续轮询模拟更新进度。

`--all` 逐台尝试其他可达的己方设备，遇到失败会汇总错误。建议先对一台目标检查运行时和外壳，再更新其余节点，最后操作本机。控制中心一次选择一台设备。

## 验证与后续工作

- `peer/server/multi_node_update.rs` 在真实 TCP 和 Noise 通道测试更新、互斥、回滚、单向委派、审批和撤权。macOS 完整更新测试使用临时 registry、签名测试应用和记录安装请求的本地外壳。测试覆盖目标端暂存及安装请求，实际桌面安装与重启需另行验证。
- `access/tests.rs` 覆盖视频仍在传输、过期信令、状态缺失。`update/npm.rs` 覆盖镜像摘要不一致。`updates.spec.ts` 覆盖旧节点、繁忙、并发审批请求匹配、重连、版本不一致及超时。
- 运行时可按本地版本指针自动回滚。桌面外壳和运行时尚不能成对自动回滚。远程界面需分别核对设备返回的两个版本与健康状态。
- 直传的双节点测试将 registry 设为不可达，验证非成员拒绝、清单版本不匹配、多块传输、篡改后拒绝激活和重新传输。后续需支持传输续传和经发布签名验证后的自动缓存。
- 后续把安装前等待空闲设计成可取消、会过期的任务，切换时重新检查授权，暂时阻止新会话进入。长期让稳定进程持有传输连接和视频会话，用新进程就绪应答和超时回退完成交接。
