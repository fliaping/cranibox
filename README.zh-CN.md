<div align="center">
  <h1>Cranibox</h1>
  <p><b>从一台电脑访问其他设备的桌面、终端和文件，也能让 Agent 按授权使用它们。</b></p>
  <p>CraniBox 通过 MCP 连接 Claude Code、Codex 等 Agent。设备之间优先直连，通信端到端加密，无需注册账号。</p>
  <p>
    <a href="README.md">English</a> &bull;
    <a href="README.zh-CN.md">中文</a>
  </p>
  <p>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/github/v/release/fliaping/cranibox?label=release" alt="最新版本"></a>
    <a href="https://www.npmjs.com/package/@fliaping/cranibox"><img src="https://img.shields.io/npm/v/@fliaping/cranibox?label=npm" alt="npm"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/fliaping/cranibox" alt="许可证：AGPL-3.0"></a>
    <img src="https://img.shields.io/badge/core-Rust-B7410E?logo=rust" alt="Rust">
    <img src="https://img.shields.io/badge/network-iroh%20P2P-0f766e" alt="iroh P2P">
  </p>
  <p>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/下载-macOS-000000?style=for-the-badge&logo=apple&logoColor=white" alt="下载 macOS 版"></a>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/下载-Windows-0078D4?style=for-the-badge&logo=windows&logoColor=white" alt="下载 Windows 版"></a>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/下载-Linux-FCC624?style=for-the-badge&logo=linux&logoColor=black" alt="下载 Linux 版"></a>
  </p>
</div>

<p align="center">
  <a href="images/screenshots/app/zh/home.png"><img src="images/screenshots/app/zh/home.png" width="960" alt="CraniBox 工作台上的设备网络、快捷操作和本机 Agent"></a>
</p>

## 从两台设备开始

在 Mac 上让 Codex 去 Windows 工作站跑测试，取回报告，再把 Linux 服务器上的预览站点转到本机浏览器。整个过程只需配对设备，并在提供服务的设备上授予对应权限。

### 1. 安装并启动

两台设备都可以安装桌面版或命令行版。桌面版内置远程桌面组件。安装包、独立 CLI 和 `SHA256SUMS` 均在 [GitHub Releases](https://github.com/fliaping/cranibox/releases/latest)。

| 平台 | 桌面版 | 独立 CLI |
|---|---|---|
| macOS 13+ · Apple Silicon | `aarch64.dmg` | `cranibox-macos-arm64` |
| macOS 13+ · Intel | `x64.dmg` | `cranibox-macos-x86_64` |
| Windows x64 | `x64-setup.exe` | `cranibox-windows-x86_64.exe` |
| Linux x64 | `.deb` 或 `.AppImage` | `cranibox-linux-x86_64` |
| Linux ARM64 | — | `cranibox-linux-arm64` |

- **macOS** 首次打开自签名应用时，可在「系统设置 → 隐私与安全性」中允许打开。共享桌面需要屏幕录制和辅助功能权限。
- **Windows** 首次系统级安装需要管理员确认。安装程序自动配置开机服务和虚拟显示驱动。已授权的设备可以直接连接 Windows 登录界面，登录后可使用该用户的终端和命令。
- **Linux** 从 1.2.2 起，CLI 需要 glibc 2.39+、OpenSSL 3、Wayland、PipeWire、libsystemd 和 libei。精简系统请先安装[运行库](docs/distribution.md#平台包)。
- **Android** 手机端使用独立构建，提供工作台、扫码配对、对话、待办通知和本机虚拟屏。[安卓手机节点](docs/android-node.md)

**用 npm 安装 CLI** 需要 Node.js 22+。平台二进制随 npm 可选依赖一起安装。

```bash
npm install -g @fliaping/cranibox@latest
cranibox --version
cranibox serve
```

国内可以在安装命令后加 `--registry=https://registry.npmmirror.com`。在终端打开 `cranibox serve` 打印的本机登录链接，默认监听 `127.0.0.1:7377`。在另一个终端执行 `cranibox ui-url` 可重新获取链接。

**macOS 和 Linux 服务器** 也可以直接安装 GitHub 上的独立 CLI。脚本按系统和架构选包，校验 SHA-256 后安装到 `~/.local/bin`，以 root 运行时安装到 `/usr/local/bin`。将对应目录加入 `PATH` 后执行以下启动命令。

```bash
curl -fsSL https://raw.githubusercontent.com/fliaping/cranibox/main/scripts/install.sh | sh
cranibox serve --daemon
cranibox serve status
```

用 `cranibox serve stop` 停止后台服务。可通过 `CRANIBOX_VERSION=v1.3.2` 固定安装版本，或用 `CRANIBOX_INSTALL_DIR` 指定目录。

### 2. 配对并授权

1. 在第一台设备打开 **设备 → 添加设备 → 邀请设备**，选择配对关系，生成二维码和链接。自己的电脑选「对等设备」，单向使用的构建机选「受控设备」，向他人开放本机部分能力选「访客」。
2. 在第二台设备扫码，或通过 **添加设备 → 加入网络** 粘贴链接。在两端核对验证码并确认。无界面节点可用 `cranibox peer pair invite` 和 `cranibox peer pair accept '<链接>'`。
3. 在**提供服务的设备**上打开 **设置 → 能力与权限**，开启要共享的能力。在 **设备 → 请求方设备 → 权限 → 逐项设置** 中选择「关闭」「询问」或「允许」并保存。

设备优先直连，无法直连时使用中继。两种路径都采用端到端加密。工作台可以查看路径和延迟，`Ctrl/⌘ K` 可搜索设备和操作。[设备组网](docs/iroh-network.md) · [身份与加密](docs/node-identity-and-e2e.md)

## 日常操作

| 想做的事 | 操作入口 |
|---|---|
| 打开远程桌面 | 进入设备详情，点击 **远程桌面** 打开独立窗口，点按钮右侧箭头可选 **在浏览器中打开**。在查看器的「显示器」菜单中可将活动窗口移到另一块屏幕。[跨屏操作](docs/remote-desktops.md) |
| 接着上次的工作 | 打开 **会话** 选择设备，或在设备详情点 **已有会话**。需要新终端时点 **打开终端**。 |
| 在另一台机器启动 Agent | 进入 **Agent 中心**，选中目标设备，点击 **重新检测**。远端检测需要终端权限。点击 **新建会话** 后，在终端按回车执行预填命令。 |
| 允许对方访问本机文件 | 在本机打开 **设置 → 能力与权限 → 文件传输权限**，选中对方，确认共享目录，勾选接收、读取、写入或管理，再点 **保存共享权限**。对方从设备详情的 **文件** 页访问。 |
| 确认请求或查看记录 | 在 **待办 → 审批** 处理请求，开启系统通知后可收到提醒。**待办 → 操作记录** 显示本机收到的操作，可按来源、类型和结果筛选。设备详情的 **操作记录** 只显示该设备向本机发起的操作。 |

## 让 Agent 使用设备

在运行 Agent 的设备上，通过 **Agent 中心 → 接入 MCP** 配置受支持的本机 Agent。也可以先确认 `cranibox` 在 Agent 的 `PATH` 中，再按所用客户端执行一条命令。

```bash
claude mcp add cranibox -- cranibox mcp
codex mcp add cranibox -- cranibox mcp
```

重启 Agent 后可以直接提要求。

> 在 Windows 工作站的 `C:\src\app` 运行测试，告诉我失败的用例，并把 `junit.xml` 复制到这里。

| MCP 工具 | 作用与授权 |
|---|---|
| `workspace_nodes` | 查找已配对设备及其在线状态。 |
| `workspace_exec`、`workspace_job`、`workspace_cancel` | 在目标设备启动命令、读取结果或取消命令。 |
| `workspace_push`、`workspace_pull` | 通过目标设备的命令执行权限传输文件或目录，校验 SHA-256。与界面中的共享目录权限相互独立。 |
| `workspace_port_forward` | 将远端 `127.0.0.1` 的 TCP 服务临时映射到运行 MCP 的设备。目标端的「端口转发」默认关闭，需要单独授权。 |

例如，把服务器上的 `127.0.0.1:3000` 转到本机 `127.0.0.1:18080` 后，就能在本机浏览器查看预览。用 `close` 关闭转发，退出 MCP 或撤销权限也会断开现有连接。[转发参数和更多 Agent 配置](docs/agents.md) · [跨平台测试示例](docs/examples/cross-platform-tests.md) · [Browser Use](docs/browser-use.md) · [Computer Use](docs/computer-use.md)

以下命令适用于 macOS 或 Linux 目标设备。将 `NODE_ID` 替换为 `cranibox nodes` 列出的目标设备 ID。

```bash
cranibox nodes
cranibox exec --node NODE_ID -- uname -a
cranibox push --node NODE_ID ./build.zip /tmp/build.zip
cranibox pull --node NODE_ID /tmp/report.txt ./report.txt
```

用 `cranibox nodes rename NODE_ID "构建机"` 设置同步名称。`cranibox completions` 支持 Bash、Zsh、Fish 和 PowerShell。在 Claude Code 中可执行 `/plugin install cranibox --marketplace fliaping/cranibox`。Codex 用户可将技能目录复制到 `~/.codex/skills/cranibox`。 [CraniBox Skill](plugins/cranibox/skills/cranibox/SKILL.md)。

## 界面预览

以下为控制中心示例数据，点击可查看原图。

<table>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/devices.png"><img src="images/screenshots/app/zh/devices.png" width="420" alt="按设备查看连接状态与延迟"></a><br><sub>按设备查看连接状态与延迟</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/device.png"><img src="images/screenshots/app/zh/device.png" width="420" alt="远程桌面、已有会话和终端"></a><br><sub>远程桌面、已有会话和终端</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/agents.png"><img src="images/screenshots/app/zh/agents.png" width="420" alt="检测目标设备上的 Agent"></a><br><sub>检测目标设备上的 Agent</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/capabilities.png"><img src="images/screenshots/app/zh/capabilities.png" width="420" alt="按设备授权本机共享目录"></a><br><sub>按设备授权本机共享目录</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/inbox.png"><img src="images/screenshots/app/zh/inbox.png" width="420" alt="审批工具和屏幕控制请求"></a><br><sub>审批工具和屏幕控制请求</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/zh/activity.png"><img src="images/screenshots/app/zh/activity.png" width="420" alt="按操作类型和结果筛选记录"></a><br><sub>按操作类型和结果筛选记录</sub></td>
  </tr>
</table>

## 更新与排障

- **安装与升级**　用 npm 安装的 CLI 可重新执行 `npm install -g @fliaping/cranibox@latest`，再重启正在运行的进程。桌面端在 **设置 → 通用 → 更新** 中选择本机或已授权远程更新的设备。受管节点可用 `cranibox update check` 检查版本，`cranibox update apply latest` 更新运行时。[1.3.2 升级与迁移说明](https://github.com/fliaping/cranibox/releases/tag/v1.3.2)
- **签名更新**　从 1.3.1 起，更新器会校验 npm 官方源、国内镜像和 GitHub 的发布签名（1.3.2 起同时支持安卓端签名远程更新）。旧版正式客户端可先在线升级一次，再使用己方设备间的签名直传。共享设备可单独授予远程更新权限，每次安装由所有者审批。
- **选择版本与来源**　从 `1.3.0` 起，默认使用稳定版，也可选择开发版或预发布版。下载来源可选自动、npm 官方、国内 npm 镜像或 GitHub Releases。完整更新需要同一版本的运行时和桌面包。GitHub 只提供已公开的 Release。[客户端分发](docs/distribution.md) · [远程更新](docs/node-remote-update.md)
- **macOS 提示签名身份不同**　`1.2.2` 与 `1.3.0` 的公开安装包使用不同的签名证书。跨证书升级时，退出应用，用目标版本的 DMG 替换「应用程序」里的 CraniBox，重新打开后检查屏幕录制和辅助功能权限。
- **配对超时**　运行 `cranibox peer pair doctor '<链接>'` 检查邀请有效期、中继、DNS 和 UDP。也可以由网络受限的一端生成邀请。
- **服务器管理**　用 `ssh -L 7377:127.0.0.1:7377 server` 访问远端本机界面。自建中继和访问策略见[设备网络](docs/iroh-network.md)和[设备访问控制](docs/device-access-control.md)。

## 参与贡献

欢迎提 Issue 和 Pull Request，见 [CONTRIBUTING](CONTRIBUTING.md)。可以从标记为 [`good first issue`](https://github.com/fliaping/cranibox/labels/good%20first%20issue) 的 Issue 开始。如果 Cranibox 对你有用，点个 ⭐ 能让更多人发现它。

## 许可证

Cranibox 采用 [GNU Affero General Public License v3.0](LICENSE)（`AGPL-3.0-only`）授权，版权所有 © 2026 fliaping（见 [NOTICE](NOTICE)）。原生低延迟远程桌面内嵌了源自 [TailRemote](https://github.com/LewisOrton/tailremote)（AGPL-3.0）的无头组件；其他捆绑第三方组件保留各自的许可证，见 [docs/licenses](docs/licenses/)。

Cranibox = cranium（脑壳）+ box。项目原名 Agent Workspace，这个名字现在属于[工作区镜像](https://github.com/fliaping/agent-workspace)；容器内命令（如 `agent-workspace-manager`）和 `AGENT_WORKSPACE_*` 环境变量沿用旧名。
