<div align="center">
  <h1>Cranibox</h1>
  <p><b>Open desktops, terminals and files across your devices. Choose what your agents can use.</b></p>
  <p>CraniBox connects Claude Code, Codex and other MCP clients to your devices. Connections prefer a direct path, use end-to-end encryption and require no CraniBox account.</p>
  <p>
    <a href="README.md">English</a> &bull;
    <a href="README.zh-CN.md">中文</a>
  </p>
  <p>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/github/v/release/fliaping/cranibox?label=release" alt="Latest release"></a>
    <a href="https://www.npmjs.com/package/@fliaping/cranibox"><img src="https://img.shields.io/npm/v/@fliaping/cranibox?label=npm" alt="npm"></a>
    <a href="LICENSE"><img src="https://img.shields.io/github/license/fliaping/cranibox" alt="License: AGPL-3.0"></a>
    <img src="https://img.shields.io/badge/core-Rust-B7410E?logo=rust" alt="Rust">
    <img src="https://img.shields.io/badge/network-iroh%20P2P-0f766e" alt="iroh P2P">
  </p>
  <p>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/Download-macOS-000000?style=for-the-badge&logo=apple&logoColor=white" alt="Download for macOS"></a>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/Download-Windows-0078D4?style=for-the-badge&logo=windows&logoColor=white" alt="Download for Windows"></a>
    <a href="https://github.com/fliaping/cranibox/releases/latest"><img src="https://img.shields.io/badge/Download-Linux-FCC624?style=for-the-badge&logo=linux&logoColor=black" alt="Download for Linux"></a>
  </p>
</div>

<p align="center">
  <a href="images/screenshots/app/en/home.png"><img src="images/screenshots/app/en/home.png" width="960" alt="CraniBox Home with device network, quick connections and local agents"></a>
</p>

## Start with two devices

From a Mac, ask Codex to run tests on a Windows workstation and bring back the results. Open a Linux development server in your local browser. Pair the devices once and choose what each one can share.

### 1. Install and start CraniBox

Install the desktop app or CLI on each device. The desktop app includes the remote desktop host. Installers, standalone binaries and `SHA256SUMS` are available on [GitHub Releases](https://github.com/fliaping/cranibox/releases/latest).

| Platform | Desktop installer | Standalone CLI |
|---|---|---|
| macOS 13+ · Apple Silicon | `aarch64.dmg` | `cranibox-macos-arm64` |
| macOS 13+ · Intel | `x64.dmg` | `cranibox-macos-x86_64` |
| Windows x64 | `x64-setup.exe` | `cranibox-windows-x86_64.exe` |
| Linux x64 | `.deb` or `.AppImage` | `cranibox-linux-x86_64` |
| Linux ARM64 | — | `cranibox-linux-arm64` |

- **macOS** may ask you to allow the self-signed app in System Settings → Privacy & Security on first launch. Sharing the desktop requires Screen Recording and Accessibility permissions.
- **Windows** asks for administrator approval during the first machine-wide installation. The installer sets up a boot service and a virtual display driver. Authorized devices can connect to the Windows sign-in screen. Commands and terminals run as the signed-in user.
- **Linux** CLI builds from 1.2.2 require glibc 2.39+, OpenSSL 3, Wayland, PipeWire, libsystemd and libei. On minimal systems, install the [runtime libraries](docs/distribution.md#平台包) first.
- **Android** has a separate build with a mobile dashboard, QR pairing, chat, approval notifications and an optional virtual display. [Android node](docs/android-node.md)

**Install the CLI with npm** using Node.js 22 or newer. Leave optional dependencies enabled so npm installs the native executable for your platform.

```bash
npm install -g @fliaping/cranibox@latest
cranibox --version
cranibox serve
```

To use the npm mirror in China, append `--registry=https://registry.npmmirror.com` to the install command. Open the local sign-in link printed by `cranibox serve`. The interface listens on `127.0.0.1:7377` by default. Run `cranibox ui-url` in another terminal to retrieve the link again.

**On macOS and Linux servers**, you can also install the standalone CLI from GitHub. The script detects the platform and verifies the download against `SHA256SUMS`. Include `~/.local/bin` in your `PATH`, or `/usr/local/bin` when installing as root.

```bash
curl -fsSL https://raw.githubusercontent.com/fliaping/cranibox/main/scripts/install.sh | sh
cranibox serve --daemon
cranibox serve status
```

Stop the background service with `cranibox serve stop`. The installer accepts `CRANIBOX_VERSION=v1.3.2` to pin a release and `CRANIBOX_INSTALL_DIR` to change the destination.

### 2. Pair and grant access

1. On the first device, open **Devices → Add device → Invite a device**. Choose **Peer device** for another trusted device of yours, **Controlled device** for a build worker, or **Guest** to share specific capabilities with someone else. Create a QR code and link.
2. On the second device, scan the QR code or paste the link under **Add device → Join a network**. Compare the codes on both devices and confirm. For headless pairing use `cranibox peer pair invite` and `cranibox peer pair accept '<link>'`.
3. On the **device providing access**, enable sharing for the relevant capability in **Settings → Capabilities**. Under **Devices → requesting device → Access → Set item by item**, choose **Off**, **Ask** or **Allow** and save.

Devices prefer a direct connection and fall back to a relay. Both paths use end-to-end encryption. Home shows the current path and latency. Press `Ctrl/⌘ K` to find a device or action. [Networking](docs/iroh-network.en.md) · [Identity and encryption](docs/node-identity-and-e2e.en.md)

## Everyday controls

| Goal | Where to go |
|---|---|
| Open a remote desktop | Select a device and click **Remote desktop** for a separate window. Use the arrow on the same button to choose **Open in browser**. Use the viewer’s display menu to move the active window between screens. [Remote desktops](docs/remote-desktops.md) |
| Resume work | Choose a device under **Sessions** or select **Existing sessions** on its page. **Open terminal** starts a new terminal. |
| Start an agent elsewhere | In **Agents**, select a target device and choose **Scan again**. Remote detection uses terminal access. Choose **New session**, then press Enter to run the prepared command. |
| Share a folder on this machine | In **Settings → Capabilities → File transfer permissions**, select the requesting device, check the folder and choose Receive, Read, Write or Manage. Click **Save sharing**. The other device can open **Files** on your device page. |
| Review requests and activity | **Inbox → Approvals** lists pending requests. Enable system notifications for alerts. **Inbox → Operation log** shows requests received here. **Activity** on a device page filters the log to requests from that device. |

## Connect your agent

On the computer running the agent, open **Agents → Connect MCP** for a supported local agent. To set up the integration manually, make sure `cranibox` is on the agent’s `PATH` and run the command for your client.

```bash
claude mcp add cranibox -- cranibox mcp
codex mcp add cranibox -- cranibox mcp
```

Restart the client, then try this prompt.

> Run the tests in `C:\src\app` on my Windows workstation. Tell me which tests failed and copy `junit.xml` back here.

| MCP tool | What it does |
|---|---|
| `workspace_nodes` | Lists connected devices and their online status. |
| `workspace_exec`, `workspace_job`, `workspace_cancel` | Starts a command on another device, reads its output or cancels it. |
| `workspace_push`, `workspace_pull` | Copies files or directories with SHA-256 verification. These tools require command access, separate from the folder permissions in the app. |
| `workspace_port_forward` | Maps a remote TCP service on `127.0.0.1` to loopback on the machine running MCP. The target’s **Port forwarding** permission defaults to Off and requires a separate grant. |

For example, forward a server’s `127.0.0.1:3000` to `127.0.0.1:18080` on your laptop and open the preview in your browser. Close it with `close`. Exiting MCP or revoking access also ends active connections. [Forwarding and other MCP clients](docs/agents.md) · [Cross-platform testing](docs/examples/cross-platform-tests.md) · [Browser Use](docs/browser-use.md) · [Computer Use](docs/computer-use.md)

For a macOS or Linux target, try these shell commands. Replace `NODE_ID` with the target ID from `cranibox nodes`.

```bash
cranibox nodes
cranibox exec --node NODE_ID -- uname -a
cranibox push --node NODE_ID ./build.zip /tmp/build.zip
cranibox pull --node NODE_ID /tmp/report.txt ./report.txt
```

Set a synchronized display name with `cranibox nodes rename NODE_ID "Build server"`. The `cranibox completions` command supports Bash, Zsh, Fish and PowerShell. Claude Code supports `/plugin install cranibox --marketplace fliaping/cranibox`. Codex users can copy the skill folder to `~/.codex/skills/cranibox`. [CraniBox skill](plugins/cranibox/skills/cranibox/SKILL.md)

## Screenshots

The control center below uses sample data. Click any image for the full view.

<table>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/en/devices.png"><img src="images/screenshots/app/en/devices.png" width="420" alt="Connection paths and latency by device"></a><br><sub>Connection paths and latency by device</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/en/device.png"><img src="images/screenshots/app/en/device.png" width="420" alt="Remote desktop, existing sessions and terminal"></a><br><sub>Remote desktop, existing sessions and terminal</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/en/agents.png"><img src="images/screenshots/app/en/agents.png" width="420" alt="Agents installed on the selected device"></a><br><sub>Agents installed on the selected device</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/en/capabilities.png"><img src="images/screenshots/app/en/capabilities.png" width="420" alt="Folder permissions for each device"></a><br><sub>Folder permissions for each device</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><a href="images/screenshots/app/en/inbox.png"><img src="images/screenshots/app/en/inbox.png" width="420" alt="Approve tool and screen control requests"></a><br><sub>Approve tool and screen control requests</sub></td>
    <td align="center" width="50%"><a href="images/screenshots/app/en/activity.png"><img src="images/screenshots/app/en/activity.png" width="420" alt="Filter activity by operation and outcome"></a><br><sub>Filter activity by operation and outcome</sub></td>
  </tr>
</table>

## Updates and troubleshooting

- **npm users** can upgrade by rerunning `npm install -g @fliaping/cranibox@latest` and restarting the process. In the desktop app, choose this device or a device authorized for remote updates under **Settings → General → Updates**. Managed nodes can run `cranibox update check` and `cranibox update apply latest` to update the runtime. [1.3.2 release notes](https://github.com/fliaping/cranibox/releases/tag/v1.3.2)
- **Signed updates** · Starting with 1.3.1, the updater checks signed releases from npm, its China mirror and GitHub (including signed Android APK remote updates in 1.3.2). Upgrade older clients online once to enable signed peer transfers. Shared devices can grant update access with approval for each installation.
- **Update channels** · Starting with `1.3.0`, the default channel is Stable. You can switch to Development or Preview. Choose automatic npm resolution, the npm registry, the China mirror or GitHub Releases. Full updates require the runtime and desktop app at the same version. The GitHub source only offers published releases. [Distribution](docs/distribution.md) · [Remote updates](docs/node-remote-update.md)
- **macOS signing identity change** The public `1.2.2` and `1.3.0` packages use different certificates. To switch identities, quit the app, replace it in Applications using the target version’s DMG, then reopen it and check Screen Recording and Accessibility permissions.
- **Pairing timeouts** Run `cranibox peer pair doctor '<link>'` to check expiry, relays, DNS and UDP. If one device is behind a restrictive network, try creating the invitation there.
- **Servers and relays** Forward the remote server’s loopback interface with `ssh -L 7377:127.0.0.1:7377 server`. [Self-host a relay](docs/iroh-network.en.md) · [Access controls](docs/device-access-control.en.md)

## Contributing

Issues and pull requests are welcome; see [CONTRIBUTING](CONTRIBUTING.md). Issues labelled [`good first issue`](https://github.com/fliaping/cranibox/labels/good%20first%20issue) are a good place to start. If Cranibox is useful to you, a ⭐ helps others find it.

## License

Cranibox is licensed under the [GNU Affero General Public License v3.0](LICENSE) (`AGPL-3.0-only`). Copyright © 2026 fliaping (see [NOTICE](NOTICE)). Native low-latency remote desktop embeds headless components from [TailRemote](https://github.com/LewisOrton/tailremote) (AGPL-3.0). Bundled third-party components keep their own licenses; see [docs/licenses](docs/licenses/).

Cranibox = cranium + box. It was formerly named Agent Workspace; that name now belongs to the [workspace image](https://github.com/fliaping/agent-workspace), and in-container commands such as `agent-workspace-manager` and `AGENT_WORKSPACE_*` variables keep it.
