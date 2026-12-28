# 客户端分发

GitHub Actions 构建节点运行时和桌面应用。GitHub Releases 提供安装包、独立 CLI、校验清单和许可文件。npm 分发采用直接发布或暂存审批，暂存的版本需通过审批后才能下载。

## 安装与设备更新

通过 npm 安装 CLI 需要 Node.js 22+：

```bash
npm install -g @fliaping/cranibox@latest
# 国内可使用镜像，二进制已包含在平台包中
npm install -g @fliaping/cranibox@latest --registry=https://registry.npmmirror.com
cranibox --version
```

已经运行受管运行时的设备可以直接更新，不需要 Node.js 或 npm：

```bash
cranibox update apply latest   # 正式版
cranibox update apply next     # 预发布
cranibox update apply dev      # main 的开发构建
# 同一 owner 的远程设备
cranibox update apply dev --node <节点ID>
```

节点读取 npm registry，下载平台包并核对 `dist.integrity`（SHA-512），再切换运行时；
未确认或崩溃时由启动器回滚。国内默认 npmmirror，镜像同步可能滞后，缺版本时回退其他
registry；可用 `CRANIBOX_NPM_REGISTRY` 覆盖。旧版本需要先手动安装具备更新能力的版本，
受管目录与启动方式见[节点远程更新](node-remote-update.md)。

### 选择更新频道和下载来源

从 1.3.0 起，控制中心在 **设置 → 通用 → 更新** 中按设备记住选择。默认是稳定版（`latest`），开发版使用 `dev`，预发布版使用 `next`。点击检查更新后，安装使用界面中核对过的精确版本。命令行可通过 `cranibox update check --help` 确认当前版本是否支持 `--source`。

```bash
cranibox update check --source npm
cranibox update check --source npmmirror
cranibox update check --source github
cranibox update apply latest --source github
```

自动模式沿用节点配置的 npm 源。选定 npm 官方、国内 npm 镜像或 GitHub 后，仅从选定来源检查和下载。GitHub 按已发布的版本标签匹配当前架构，使用 Release 附件的 SHA-256 摘要校验。只有发布到 GitHub Releases 的开发版才会出现在 GitHub 来源中。

支持完整更新的桌面应用会同时检查运行时与同版本桌面包。若 npm 正在分批发布，可换来源或等同步完成再检查。远程完整更新由目标的 `remote_full` 能力决定。目标版本较旧时，选自动模式或先在目标设备安装新版。签名直传使用 `--direct`，与 `--source` 互斥。

macOS 会检查新应用是否满足当前应用的签名要求。GitHub 和 npm 已发布的 `1.2.2` 桌面应用使用此前的发布证书。后续构建与本地打包共用同一张[固定签名证书](node-desktop-and-device-mesh.md)。如果新旧应用的签名身份不同，需手动用目标版本的 DMG 替换应用，并核对屏幕录制和辅助功能权限。

## 无 Node.js 的安装（脚本）

无界面的 Linux、容器或 Mac 上可以直接装 Release 里的独立 CLI：

```bash
curl -fsSL https://raw.githubusercontent.com/fliaping/cranibox/main/scripts/install.sh | sh
```

脚本识别 Linux x86_64/arm64 与 macOS arm64/x86_64，下载对应的 `cranibox-<系统>-<架构>` 与
`SHA256SUMS`，校验 SHA-256 不一致则不安装；非 root 装到 `~/.local/bin`（不在 PATH 时给出提示），
root 装到 `/usr/local/bin`。可用 `CRANIBOX_INSTALL_DIR`、`CRANIBOX_VERSION`（tag 或版本号）、
`CRANIBOX_DOWNLOAD_BASE`（镜像目录）调整。测试见 `tests/test_install_script.py`。

没有 systemd 等服务管理器时，用内置的后台模式：

```bash
cranibox serve --daemon    # 新会话中后台运行；pid 写入设置目录下的 serve.pid，日志追加到 logs/serve.log
cranibox serve status      # 运行中返回 0，未运行返回 3
cranibox serve stop        # 向整个会话发 SIGTERM，20 秒未退出再 SIGKILL，并清理 pid 文件
```

`--daemon` 之外的参数（`--listen`、`--relay-listen` 等）原样传给后台进程；受管运行时照常启动
和自更新。设置目录跟随 `--config`（Linux 默认 `~/.config/cranibox`）。

## 平台包

入口包为 `@fliaping/cranibox`，平台包均包含**无 GUI 的独立 CLI / 节点运行时**：

| 平台 | 构建文件名 | npm 平台包 |
| --- | --- | --- |
| macOS Apple Silicon | `cranibox-macos-arm64` | `@fliaping/cranibox-darwin-arm64` |
| macOS Intel | `cranibox-macos-x86_64` | `@fliaping/cranibox-darwin-x64` |
| Linux x64 / glibc | `cranibox-linux-x86_64` | `@fliaping/cranibox-linux-x64-gnu` |
| Windows x64 | `cranibox-windows-x86_64.exe` | `@fliaping/cranibox-win32-x64` |
| Linux arm64 / glibc | `cranibox-linux-arm64` | `@fliaping/cranibox-linux-arm64-gnu` |

从 1.2.2 起，Linux x64 和 arm64 节点都使用 Ubuntu 24.04 构建，需要 glibc 2.39 及以上、OpenSSL 3、Wayland、PipeWire、libsystemd 和 libei。精简系统在使用 CLI 或 npm 包之前，可先在 Ubuntu 24.04 上安装运行库。桌面端的 deb 包会声明这些依赖。

```bash
sudo apt install libssl3t64 libwayland-client0 libpipewire-0.3-0t64 libsystemd0 libei1
```

`cranibox serve` 启动设备节点。依赖旧容器控制台的镜像在迁移前应保留与镜像匹配的版本，1.2.2 已移除 `ctl`、`service` 和 `serve --config-root`。macOS 桌面版需要 macOS 13 或更高版本。Windows 桌面版采用系统级安装，首次安装和从用户级安装迁移时需要管理员权限。

桌面应用另有四个包，只在本机完整更新时下载，不是入口包的依赖：

| 平台 | npm 包 | 内容 |
| --- | --- | --- |
| macOS Apple Silicon | `@fliaping/cranibox-desktop-darwin-arm64` | `app/Cranibox.app`（取自 `.dmg`） |
| macOS Intel | `@fliaping/cranibox-desktop-darwin-x64` | `app/Cranibox.app`（取自 `.dmg`） |
| Linux x64 / glibc | `@fliaping/cranibox-desktop-linux-x64-gnu` | `app/Cranibox.AppImage` |
| Windows x64 | `@fliaping/cranibox-desktop-win32-x64` | `app/cranibox-setup.exe`（NSIS 安装程序） |

平台包中的命令位于 `bin/cranibox`（Windows 为 `bin/cranibox.exe`），同时附带 LICENSE 和
第三方许可证。入口包的 `optionalDependencies` 精确固定到相同版本；没有 postinstall，
安装时不从 GitHub 下载。CLI 在桌面应用打包前复制保存，避免被应用的同名二进制覆盖。

Linux glibc 下限取决于 CI 的 Ubuntu runner；暂不支持 musl。Linux arm64 有 CLI 的 npm 平台包，暂无桌面应用包。Intel Mac 的 CLI 与桌面应用为独立构建（`cranibox-macos-x86_64` 和 `*_x64.dmg`），不是通用二进制。
从 1.3.1 起，GitHub Actions 在 release-signing 环境中使用独立的 Ed25519 签名密钥。仅 main 和版本标签可进入该环境。正式版和开发版分别生成一份 release-signature.json，记录版本、GitHub 文件摘要、npm 包名和原生文件摘要。npm 分发复用这份签名。客户端在安装在线更新前，使用源码内置的公钥核验，缺少签名、签名无效或内容不符时终止。节点直传使用独立的[发布机密钥](node-remote-update.md)。

打包时校验 ELF / Mach-O / PE 架构，并核对 `SHA256SUMS` 的文件清单与 SHA-256。
Release 中的校验清单覆盖全部安装包、CLI 和许可证附件；下载完整附件后可运行
`sha256sum --check SHA256SUMS`。现有桌面应用签名流程保持不变。

## 首次发布（引导）

> 现有包已完成引导并配置了 Trusted Publisher。新增 `@fliaping/cranibox-linux-arm64-gnu`、
> `@fliaping/cranibox-darwin-x64` 和 `@fliaping/cranibox-desktop-darwin-x64` 时，需要先按下面的步骤
> 做一次暂存审批并添加 Trusted Publisher，再把 dev 频道切回 direct，否则 dev 频道的直接发布会失败。
> 审批与 `npm trust` 需要 npm >= 11.15 和交互式终端；`approve-staged.py --version <版本>` 只处理指定版本。

首次包尚不存在时，可直接暂存创建，无需先运行 `npm publish`。现有 `NPM_TOKEN`
只有 stage 权限：它可以暂存，但不能直接发布；暂存本身不要求 2FA，审批才需要。
确认该 secret 已配置在仓库或 GitHub 的 `npm` environment，然后按以下顺序操作：

1. 开启发布并选择暂存模式：

   ```bash
   gh variable set CRANIBOX_PUBLISH_NPM --body true --repo fliaping/cranibox
   gh variable set CRANIBOX_NPM_DEV_PUBLISH_MODE --body stage --repo fliaping/cranibox
   ```

2. 将包含这些发布工具的修改推送到 main（`git push origin main`），等待 CI 完成。
   CI 使用 Node.js 24，stage 模式在 setup-node 后升级 npm 并输出版本
   （要求 npm >= 11.15.0、Node >= 22.14），从解包目录按四个桌面应用包、五个平台包、入口包的顺序暂存。
   **stage 模式下每次 main 构建都暂存一个 dev 版本**，每个 run 只调用一次实际暂存流程；
   引导完成后及时切换 direct。Actions summary 给出结果和审批入口。

3. 本机使用满足上述版本要求的 npm，以有审批权限且启用 2FA 的账号登录，先查看再审批：

   ```bash
   python scripts/release/approve-staged.py
   python scripts/release/approve-staged.py --approve
   ```

   脚本处理这十个包（四个桌面应用包、五个平台包、入口包）的所有待审批版本，先列清单，
   再逐个审批。默认走浏览器验证（WebAuthn / 通行密钥）：npm 为每个包打印一个
   `https://www.npmjs.com/auth/cli/...` 链接，在浏览器打开并确认；确认页勾选 5 分钟内
   不再验证，后续包即可连续完成。使用验证器 App 时传 `--otp <OTP>`，输出会被隐藏。
   失败后重跑处理剩余项。也可运行 `npm stage list @fliaping/cranibox --json`
   （平台包分别查询）、`npm stage approve <stage-id> --otp <OTP>`，或在 npmjs.com
   对应包页面审批。操作有误时用 `python scripts/release/approve-staged.py --reject`
   批量拒绝（同样需要 2FA），或逐项 `npm stage reject <stage-id> --otp <OTP>`。

4. 在 npm Settings 为上述每个包**逐个**添加 Trusted Publisher（包须已发布过一次）：
   GitHub repository 为 `fliaping/cranibox`，workflow filename 为 `rust-runtime.yml`，
   environment 为 `npm`。tag 发布由 `rust-runtime.yml` 调用 `distribute.yml`，OIDC 按调用方
   验证，同一配置即可覆盖；每个包只能配一个 Trusted Publisher，因此手动运行
   `distribute.yml` 补发时不匹配，需用 stage 模式。流水线已有 `id-token: write` 和 provenance。

5. 每个新增包的 OIDC 配置完成后，dev 频道切换为直接发布：

   ```bash
   gh variable set CRANIBOX_NPM_DEV_PUBLISH_MODE --body direct --repo fliaping/cranibox
   ```

   dev 发布（`rust-runtime.yml`）读 `CRANIBOX_NPM_DEV_PUBLISH_MODE`，未设置时为 `direct`；
   tag 发布（`distribute.yml`）读 `CRANIBOX_NPM_PUBLISH_MODE`，保持 `stage` 则正式版仍需
   人工审批。两者都改为 direct 后才能删除临时 token：

   ```bash
   gh variable set CRANIBOX_NPM_PUBLISH_MODE --body direct --repo fliaping/cranibox
   gh secret delete NPM_TOKEN --env npm --repo fliaping/cranibox
   # 如果 token 配置在仓库级，则删除仓库级 secret；两处都有则都删除
   gh secret delete NPM_TOKEN --repo fliaping/cranibox
   ```

   此后 main 的 dev 发布由 GitHub OIDC 自动完成，不需要 token、2FA 或人工审批。
   两个变量未设置时默认均为 `direct`，只接受 `stage` / `direct`。

**暂存会占用该 SemVer 版本号，且暂存的 dist-tag 不可修改。** 标签选错需要拒绝后重新
暂存，并使用新版本号（dev 可通过下一次 main push 生成）；不能覆盖不同内容的同版本。
默认包名为 `@fliaping/cranibox`；自定义时设置仓库变量 `CRANIBOX_NPM_PACKAGE`，
本机审批脚本设置同名环境变量或传 `--package-name @scope/name`，并同步安装说明和设备包名。
npmmirror 不需要发布凭据。

## 正式版、预发布与 dev

- **正式版 / 预发布：** 更新 CLI Cargo、Tauri、桌面前端与 npm 入口包的版本及相应
  lockfile，再创建不可变的 `vX.Y.Z` 或 `vX.Y.Z-beta.N` tag。CI 通过后创建 GitHub Release，
  调用 `distribute.yml` 下载归档、校验 SHA256SUMS 并打包。版本必须一致，禁止 build metadata。
  npm 按四个桌面应用包、五个平台包、入口包的顺序发布，确保旧客户端从运行时标签发现版本时能获取对应桌面包。正式版使用 `latest`，预发布使用 `next`。
- **开发构建**　推送到 main 并触发构建后，CI 在 desktop、native、Wayland 和分发测试
  全部通过后使用 `publish-dev` 发布 `<下一个补丁版本>-dev.<github.run_number>`。
  `--version` 覆盖全部 npm 包的版本及精确依赖，不修改源码版本，也不检查 tag / Cargo
  版本一致性；仍严格校验 SemVer，禁止 build metadata。开发包显式使用 `--dist-tag dev`，
  不会推进 `latest` 或 `next`。
- **二进制版本号：** CI 用 `scripts/release/build-version.py` 算出本次构建的发布版本（tag 为
  tag 版本，其余为上面的 dev 版本），写入 `CRANIBOX_BUILD_VERSION` 后再编译独立 CLI、Linux
  arm64 CLI 和桌面应用。`crates/cranibox` 与桌面应用在编译期用 `option_env!` 读取它，所以
  `cranibox --version`、桌面应用作为命令行（`/usr/local/bin/cranibox` 指向 App 内的程序）、
  Info.plist 和 npm 包版本一致，例如都是 `1.2.2-dev.357`；Cargo.toml 不会被改动。本地构建未设置
  该变量时仍报告 Cargo 版本。CI 会检查 `--version` 与 `CRANIBOX_BUILD_VERSION` 相同。

未启用发布变量时 CI 仍构建和测试。国内通知升级前应确认镜像已同步目标版本及全部平台包。

## 重试与验证

Actions 的 **Distribute Cranibox** 可输入已有 Release tag 补发；默认 `dry_run=true`，
只校验和打包，确认后关闭 dry run 发布。tag 必须包含发布工具。dev 重跑沿用原 run number，
版本不变。两条路径共用 `publish-npm.py`：已发布版本只有 `dist.integrity` 与当前 tarball
完全一致才跳过；内容不同则报错，必须发布新版本。跳过已有版本不会重设 dist-tag。
stage 模式还查询 `npm stage list`，必要时查询 `npm stage view`：同版本、同标签且
完整性相同才跳过已有暂存；标签或内容不同、元数据无法核实时均报错。
`--mode stage --dry-run` 只演练目录暂存，不查询线上版本、不暂存，也不要求 OTP。

打包结果保存在 Actions artifact `cranibox-distribution-<tag>` 或
`cranibox-distribution-dev-<run_number>`，保留 14 天，包含校验后的产物、npm 包、
tarball 与 `publish-plan.json`。

```bash
# assets/ 包含完整 Release、release-signature.json 及 SHA256SUMS
python3 scripts/release/build-npm.py --tag v1.3.1 --require-signature --apps assets --assets assets --output dist/npm
python3 scripts/release/publish-npm.py --directory dist/npm --dry-run

# 开发构建覆盖版本；使用另一空目录
python3 scripts/release/build-npm.py --version 1.3.2-dev.42 --require-signature --apps dev-assets --assets dev-assets --output dist/npm-dev
python3 scripts/release/publish-npm.py --directory dist/npm-dev --dist-tag dev --dry-run

python3 -m unittest discover -s tests -p test_distribution.py -v
```

## 包管理器清单（尚未发布）

仓库的 [`packaging/`](../packaging/README.md) 目录里有 Homebrew formula、Scoop 清单、winget 清单和 AUR `cranibox-bin` PKGBUILD，版本和校验和应对应当前 GitHub Release。它们还没有推到 Homebrew tap、Scoop 源、winget-pkgs 或 AUR。发布方式见该说明；发新版时用 `python3 scripts/release/bump-packaging.py --tag vX.Y.Z` 更新清单。
