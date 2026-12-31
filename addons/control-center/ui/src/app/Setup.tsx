import { Check, CircleAlert, FolderSync, Globe, KeyRound, Lock, Monitor, MonitorUp, MousePointerClick, Plus, Power, ShieldCheck, Sparkles, SquareTerminal } from "lucide-react";
import { useCallback, useState, type ReactNode } from "react";
import { useNavigate } from "react-router-dom";
import type { Capabilities, Capability, CapabilityAction, InstallPlan } from "../personal/api";
import { InstallPlanSheet, macProvider, MacPermissionsChecklist, pendingPermission, usePermissionRefresh } from "./Capabilities";
import { useIdentity } from "./Network";
import { RecoveryCreator } from "./Identity";
import { inShell, shellCall, type ShellStatus } from "./shell";
import { savePreferences, store, useApp } from "./store";
import { Alert, Card, formatDeviceLabel, localizeMessage, Pill, type Translate } from "./ui";

type Step = "permissions" | "identity" | "devices";
const steps: Step[] = ["permissions", "identity", "devices"];
type Row = { id: string; icon: typeof Monitor; title: string; detail: string; state: "ready" | "todo" | "manual" | "unavailable"; note?: string; fix?: () => Promise<void> };
type Highlight = { id: string; icon: typeof Monitor; title: string; badge: string; detail: string };

function featureHighlights(t: Translate): Highlight[] {
  return [
    {
      id: "remote-desktop",
      icon: Monitor,
      title: t("远程桌面", "Remote desktop"),
      badge: t("隐私黑屏 · 硬件直连", "Privacy blackout · Direct"),
      detail: t(
        "内嵌 TailRemote（WebRTC 硬件加速 + 自动打洞直连），低延迟跨平台操控 Mac / Windows / Linux / 手机；支持隐私黑屏防窥、断开自动锁屏与跨屏移窗。",
        "Embedded TailRemote (hardware WebRTC + NAT traversal) for low-latency control across Mac, Windows, Linux & Android, with privacy blackout, auto-lock on disconnect, and cross-screen window moving.",
      ),
    },
    {
      id: "extend-screen",
      icon: MonitorUp,
      title: t("无线扩展屏幕", "Wireless extended screen"),
      badge: t("Sidecar 副屏体验", "Sidecar-style display"),
      detail: t(
        "本机一键创建虚拟屏并扩展到另一台带物理屏幕的电脑；本机保持正常亮屏不黑屏，物理鼠标滑出屏幕边缘即可无缝操作副屏。",
        "Create a virtual display and extend it onto another computer with a physical monitor. Your main display stays active while your physical mouse slides seamlessly onto the extended screen.",
      ),
    },
    {
      id: "agent-shell",
      icon: SquareTerminal,
      title: t("Agent Shell 与跨机终端", "Agent Shell & remote terminals"),
      badge: t("Agent 基座", "Agent foundation"),
      detail: t(
        "一键打开任意设备的持久化终端会话，并为 Claude Code、Codex 等 AI Agent 提供跨设备 Shell 命令执行、项目协作与后台任务能力。",
        "Open persistent terminal sessions on any paired device and give AI agents like Claude Code and Codex cross-device shell execution, project access, and task automation.",
      ),
    },
    {
      id: "file-transfer",
      icon: FolderSync,
      title: t("点对点加密文件传输", "Encrypted peer file transfer"),
      badge: t("不经云盘中转", "Direct P2P"),
      detail: t(
        "设备间拖拽即可端到端加密直传大文件与项目目录，无需第三方云盘；Agent 也可在授权范围内跨设备读写与同步文件。",
        "Drag and drop files directly between devices over end-to-end encryption without cloud storage, and let authorized agents read, write, and sync project files across machines.",
      ),
    },
    {
      id: "approval-audit",
      icon: ShieldCheck,
      title: t("审批审核与权限隔离", "Approvals & access governance"),
      badge: t("最小权限 · 远程审批", "Least privilege · Remote review"),
      detail: t(
        "按设备、按能力独立配置「允许 / 每次询问 / 关闭」；高风险命令、电脑操控与远程更新支持主力机远程审批，所有操作完整审计留痕。",
        "Set Allow, Ask, or Off per device and capability. High-risk commands, computer control, and updates require explicit review — including remote approval from your main device — with full audit logs.",
      ),
    },
    {
      id: "zero-account",
      icon: Lock,
      title: t("零账号私网 & 订阅共享", "Zero-account mesh & shared models"),
      badge: t("端到端加密", "E2E encrypted"),
      detail: t(
        "无需注册云端账号，扫码或配对链接即组成私有加密网络；同一身份下的设备自动发现彼此并同步模型订阅与凭据。",
        "No central account needed — pair via QR code or link into a private encrypted mesh. Devices of the same identity discover each other automatically and sync model subscriptions.",
      ),
    },
  ];
}

function FeatureOverview({ t }: { t: Translate }) {
  const items = featureHighlights(t);
  return <section className="cx-setup-features-wrap" aria-label={t("核心功能一览", "Core capabilities")}>
    <div className="cx-setup-features-head">
      <strong>{t("CraniBox 能为你做什么", "What CraniBox gives your devices")}</strong>
      <span className="cx-muted cx-small">{t("端到端加密互联 · 屏幕协作 · AI Agent 安全基座", "Encrypted mesh · Screen collaboration · Safe AI agent foundation")}</span>
    </div>
    <div className="cx-setup-features">
      {items.map(item => <div key={item.id} className="cx-setup-feature">
        <div className="cx-setup-feature-top">
          <span className="cx-card-icon"><item.icon size={17} aria-hidden="true" /></span>
          <div className="cx-grow">
            <strong>{item.title}</strong>
            <span className="cx-setup-feature-badge">{item.badge}</span>
          </div>
        </div>
        <p className="cx-muted">{item.detail}</p>
      </div>)}
    </div>
  </section>;
}

/** First launch: everything Cranibox needs from this device, asked for in one place. */
export function SetupGuide() {
  const { t, api, setPairing, thisDevice } = useApp();
  const navigate = useNavigate();
  const [step, setStep] = useState<Step>("permissions");
  const finish = async (pair = false) => {
    store("cranibox.onboarded", "1");
    navigate("/app/home", { replace: true });
    await savePreferences(api, { onboarded: true });
    if (pair) setPairing(true);
  };
  const labels: Record<Step, string> = {
    permissions: t("功能与权限", "Capabilities & permissions"),
    identity: t("身份与审批安全", "Identity & safety"),
    devices: t("设备互联与上手", "Connect devices"),
  };
  return <div className="cx-setup">
    <div className="cx-page-head"><div><h1>{t("欢迎使用 CraniBox", "Welcome to CraniBox")}</h1>
      <p>{t("用一套端到端加密私网，把远程桌面、无线扩展屏与 AI Agent 基座能力统一到所有设备上。", "Bring remote desktop, wireless extended screens, and AI agent foundations together across your devices in one encrypted mesh.")}{thisDevice ? " · " + formatDeviceLabel(thisDevice.name, thisDevice.node_id, t).label : ""}</p></div>
      <div className="cx-actions"><button className="cx-btn ghost" onClick={() => void finish()}>{t("跳过向导", "Skip setup")}</button></div></div>
    <ol className="cx-steps" aria-label={t("设置步骤", "Setup steps")}>
      {steps.map((item, index) => <li key={item} aria-current={item === step ? "step" : undefined} className={steps.indexOf(step) > index ? "done" : ""}>
        <button onClick={() => setStep(item)}><span>{steps.indexOf(step) > index ? <Check size={14} aria-hidden="true" /> : index + 1}</span>{labels[item]}</button></li>)}
    </ol>
    {step === "permissions" && <PermissionsStep next={() => setStep("identity")} />}
    {step === "identity" && <IdentityStep back={() => setStep("permissions")} next={() => setStep("devices")} />}
    {step === "devices" && <DevicesStep back={() => setStep("identity")} finish={finish} />}
  </div>;
}

function DevicesStep({ back, finish }: { back: () => void; finish: (pair?: boolean) => Promise<void> }) {
  const { t } = useApp();
  return <div className="cx-stack">
    <Card label={t("设备互联与上手", "Connect devices")}>
      <div className="cx-card-head"><span className="cx-card-icon"><Plus size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("连接你的其他设备", "Connect your other devices")}</h3>
        <p className="cx-muted">{t("在另一台电脑、服务器或手机上安装 CraniBox，然后在这里生成配对二维码或链接；也可输入运行 CraniBox 的服务器地址。同一身份的设备会自动互信并优先打洞直连。", "Install CraniBox on another computer, server, or phone, then create a pairing QR code or link here — or enter a server address. Devices in your identity trust each other and connect directly whenever possible.")}</p></div></div>
      <ul className="cx-setup-tips">
        <li><Monitor size={15} aria-hidden="true" /><span><strong>{t("远程桌面与隐私黑屏", "Remote desktop & privacy screen")}</strong>：{t("在「设备」页点击任意在线设备的「桌面」即可低延迟操控；远控时默认黑屏防窥、断开自动锁屏。", "Click Desktop on any online device under Devices for low-latency control with automatic privacy blackout and lock-on-disconnect.")}</span></li>
        <li><MonitorUp size={15} aria-hidden="true" /><span><strong>{t("一键无线扩展屏幕", "One-click wireless extended screen")}</strong>：{t("在「设备」页「本机」行点击「扩展屏幕」，选一台带物理屏幕的电脑即可将其变为无线副屏。", "Click Extend screen on this device's row to turn another computer with a physical monitor into a wireless second display.")}</span></li>
        <li><SquareTerminal size={15} aria-hidden="true" /><span><strong>{t("Agent Shell、文件与审批", "Agent shell, files & approvals")}</strong>：{t("在「工作台」或设备页使用跨机终端、拖拽传文件；所有高风险操作都会按你的权限策略拦截并在「待办」等待审批。", "Run remote terminals, drag-and-drop file transfers, and launch AI agents from Home or Devices; sensitive actions wait for your approval in Inbox.")}</span></li>
      </ul>
      <div className="cx-actions" style={{ marginTop: 14 }}>
        <button className="cx-btn" onClick={back}>{t("上一步", "Back")}</button>
        <button className="cx-btn" onClick={() => void finish()}>{t("稍后再说", "Later")}</button>
        <button className="cx-btn primary" onClick={() => void finish(true)}><Plus size={15} aria-hidden="true" />{t("添加设备并完成", "Add a device and finish")}</button>
      </div>
    </Card>
  </div>;
}

function rows(data: Capabilities | null, shell: ShellStatus | null, act: (item: Capability, action: CapabilityAction, body?: unknown) => Promise<void>, setAutostart: (on: boolean) => Promise<void>, t: Translate): Row[] {
  const item = (id: string) => data?.items.find(entry => entry.id === id);
  const has = (entry: Capability | undefined, action: CapabilityAction) => !!entry?.actions.includes(action);
  const result: Row[] = [];
  const desktop = item("desktop");
  if (desktop) {
    const missingScreen = desktop.permissions.some(p => p.id === "screen_recording" && p.state === "denied");
    const missingAccess = desktop.permissions.some(p => p.id === "accessibility" && p.state === "denied");
    const ready = desktop.sharing.enabled && desktop.provider.running;
    result.push({
      id: "desktop", icon: Monitor, title: t("远程桌面与扩展屏", "Remote desktop & extended screen"),
      detail: t("通过内嵌 TailRemote（WebRTC 硬件加速）同时驱动「远程桌面」与「无线扩展屏幕」，支持隐私黑屏与跨屏移窗。", "Powers both Remote desktop and Wireless extended screen via embedded TailRemote (hardware WebRTC), including privacy screen and cross-screen window moving."),
      state: ready ? "ready" : desktop.provider.installed ? "todo" : "manual",
      note: missingScreen
        ? t("远程查看与扩展屏需要屏幕录制权限。", "Remote viewing and extended screen need Screen Recording.")
        : missingAccess
          ? t("远程控制与跨屏移窗需要辅助功能权限。", "Remote control and moving windows need Accessibility.")
          : !desktop.provider.running
            ? (desktop.provider.kind === "tailremote" ? t("点击开启将启动内嵌 TailRemote 并共享此屏幕。", "Turn on to start embedded TailRemote and share this screen.") : localizeMessage(desktop.error, t) || undefined)
            : undefined,
      fix: async () => {
        if (!desktop.provider.running && has(desktop, "start")) await act(desktop, "start");
        else if (!desktop.sharing.enabled && has(desktop, "enable")) await act(desktop, "enable");
      },
    });
  }
  const computer = item("computer");
  if (computer) {
    const missing = computer.permissions.find(p => p.state === "denied");
    const shared = computer.provider.kind === "cua-embedded" && desktop?.provider.kind === "tailremote";
    result.push({
      id: "computer", icon: MousePointerClick, title: "Computer Use",
      detail: t("让 Agent 看到屏幕并使用鼠标键盘（复用上方同一份系统权限）。每次会话仍会经过审批询问。", "Let agents see the screen and use mouse and keyboard (reuses the same system permissions above). Each session still asks for your approval first."),
      state: !computer.provider.installed ? "manual" : !shared && computer.permissions.some(pendingPermission) ? "todo" : computer.sharing.enabled ? "ready" : "todo",
      note: !computer.provider.installed ? t("需要先安装组件，点击「安装」后会先给你看下载来源。", "Needs a component first. Install shows you the download before anything runs.") : missing ? t("请先开启缺少的系统权限。", "Enable the missing system permissions.") : undefined,
      fix: async () => {
        if (!computer.provider.installed) return;
        if (missing && !shared && has(computer, "request_permissions")) await act(computer, "request_permissions", { permission: missing.id });
        if (!computer.sharing.enabled && has(computer, "enable")) await act(computer, "enable").catch(() => undefined);
      },
    });
  }
  const browser = item("browser");
  if (browser) result.push({
    id: "browser", icon: Globe, title: t("浏览器自动化", "Browser automation"),
    detail: t("让 Agent 复用你正在使用的 Chrome（保留登录状态），每次连接都会由你确认允许。", "Let agents use your existing signed-in Chrome; Chrome asks you to allow each connection."),
    state: browser.sharing.enabled && browser.provider.running ? "ready" : browser.provider.installed ? "todo" : "unavailable",
    note: browser.sharing.mode === "profile" && !browser.provider.running ? t("在打开的 Chrome 页面中勾选「允许远程调试」。", "In the Chrome page that opens, allow remote debugging.") : !browser.provider.installed ? t("没有找到 Chrome、Edge、Brave 或 Chromium。", "No Chrome, Edge, Brave or Chromium found.") : undefined,
    fix: async () => {
      if (has(browser, "use_profile")) await act(browser, "use_profile");
      else if (browser.sharing.mode === "profile" && has(browser, "open_settings")) await act(browser, "open_settings");
      else if (has(browser, "enable")) await act(browser, "enable");
    },
  });
  if (shell) result.push({
    id: "autostart", icon: Power, title: t("登录时启动", "Start at login"),
    detail: t("开机后在后台保持这台设备在线，其他设备和 Agent 随时可以连接与协作。", "Keep this device online in the background after sign-in so your other devices and agents can always reach it."),
    state: shell.autostart ? "ready" : "todo",
    fix: () => setAutostart(true),
  });
  return result;
}

function PermissionsStep({ next }: { next: () => void }) {
  const { t, api } = useApp();
  const [data, setData] = useState<Capabilities | null>(null), [shell, setShell] = useState<ShellStatus | null>(null);
  const [busy, setBusy] = useState(""), [error, setError] = useState(""), [plan, setPlan] = useState<InstallPlan | null>(null);
  const read = useCallback(async () => {
    try { setData(await api.call<Capabilities>("GET", "/capabilities")); } catch (problem) { setError(problem instanceof Error ? problem.message : String(problem)); }
    if (inShell()) try { setShell(await shellCall<ShellStatus>("status")); } catch { /* Older desktop apps. */ }
  }, [api]);
  const permCap = macProvider(data);
  const permMissing = !!permCap?.permissions.some(pendingPermission);
  const load = usePermissionRefresh(read, permMissing);
  const act = useCallback(async (item: Capability, action: CapabilityAction, body?: unknown) => {
    await api.call("POST", "/capabilities/" + encodeURIComponent(item.id) + "/" + action, body ?? {});
  }, [api]);
  const setAutostart = useCallback(async (enabled: boolean) => { setShell(await shellCall<ShellStatus>("autostart", { enabled })); }, []);
  const list = rows(data, shell, act, setAutostart, t);
  async function runPermAction(action: CapabilityAction, body?: unknown) {
    if (!permCap) return;
    setBusy("macos-perm"); setError("");
    try { await act(permCap, action, body); }
    catch (problem) { setError(localizeMessage(problem instanceof Error ? problem.message : String(problem), t)); }
    setBusy("");
    await load();
  }

  async function run(ids: string[], all = false) {
    setError("");
    if (all && permCap?.id === "desktop" && permCap.actions.includes("request_permissions")) {
      const denied = permCap.permissions.filter(p => p.state === "denied");
      if (denied.length) {
        setBusy("macos-perm");
        try { await act(permCap, "request_permissions", denied.length === 1 ? { permission: denied[0].id } : {}); }
        catch (problem) { setError(localizeMessage(problem instanceof Error ? problem.message : String(problem), t)); }
      }
    }
    for (const id of ids) {
      const row = list.find(entry => entry.id === id);
      if (!row?.fix || row.state === "ready") continue;
      setBusy(id);
      try { await row.fix(); } catch (problem) { setError((row.title + ": ") + localizeMessage(problem instanceof Error ? problem.message : String(problem), t)); }
    }
    setBusy("");
    await load();
  }
  async function install() {
    setBusy("computer"); setError("");
    try { setPlan(await api.call<InstallPlan>("POST", "/capabilities/computer/install_plan", {})); }
    catch (problem) { setError(problem instanceof Error ? problem.message : String(problem)); }
    setBusy("");
  }
  async function runInstall(plan: InstallPlan) {
    setBusy("computer"); setError("");
    try { await api.call("POST", "/capabilities/computer/install", { plan_id: plan.plan_id }); setPlan(null); }
    catch (problem) { setError(problem instanceof Error ? problem.message : String(problem)); }
    setBusy(""); await load();
  }
  const pending = list.filter(row => row.state === "todo");
  const canEnable = pending.length > 0 || (permCap?.id === "desktop" && permCap.actions.includes("request_permissions") && permCap.permissions.some(p => p.state === "denied"));
  return <section className="cx-setup-section" aria-label={t("权限与能力", "Permissions")}>
    <FeatureOverview t={t} />
    <div className="cx-card-head cx-setup-head"><span className="cx-card-icon"><ShieldCheck size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("为这台设备开启能力与系统权限", "Enable capabilities & permissions on this device")}</h3>
      <p className="cx-muted">{t("点「全部开启」会依次启用下面各项能力；Shell 终端与文件传输默认随节点就绪，随时可在「权限」页按设备细粒度管控。", "Turn on all enables everything below in order. Shell terminals and file transfer are ready by default and can be controlled per device under Permissions.")}</p></div>
      <button className="cx-btn pill" disabled={!!busy || !canEnable} onClick={() => void run(pending.map(row => row.id), true)}><Sparkles size={15} aria-hidden="true" />{canEnable ? t("全部开启", "Turn on all") : permMissing ? t("等待生效", "Pending") : t("已全部开启", "All on")}</button></div>
    {error && <Alert>{error}</Alert>}
    {!data && !error && <p className="cx-muted" role="status">{t("正在检测…", "Checking…")}</p>}
    {permCap && permMissing && <div className="cx-setup-perm-card">
      <h3>{t("macOS 系统权限", "macOS system permissions")}</h3>
      <MacPermissionsChecklist item={permCap} busy={!!busy} act={runPermAction} />
    </div>}
    <ul className="cx-setup-list cx-grouped-list">{list.map(row => <li key={row.id}>
      <span className={"cx-card-icon " + (row.state === "ready" ? "" : "muted")}><row.icon size={18} aria-hidden="true" /></span>
      <div className="cx-grow"><strong>{row.title}</strong><small className="cx-muted">{row.detail}</small>{row.note && row.state !== "ready" && <small className="cx-setup-note"><CircleAlert size={13} aria-hidden="true" /> {row.note}</small>}</div>
      <SetupState state={row.state} t={t}>
        {row.id === "computer" && row.state === "manual" ? <button className="cx-btn small" disabled={!!busy} onClick={() => void install()}>{t("安装…", "Install…")}</button>
          : row.state !== "ready" && row.state !== "unavailable" && <button className="cx-btn small" disabled={!!busy} onClick={() => void run([row.id])}>{busy === row.id ? t("处理中…", "Working…") : t("开启", "Turn on")}</button>}
      </SetupState>
    </li>)}</ul>
    <div className="cx-actions cx-setup-foot"><button className="cx-btn primary" onClick={next}>{t("下一步", "Next")}</button></div>
    {plan && <InstallPlanSheet plan={plan} busy={!!busy} t={t} onClose={() => setPlan(null)} onRun={() => void runInstall(plan)} />}
  </section>;
}
function SetupState({ state, t, children }: { state: Row["state"]; t: Translate; children: ReactNode }) {
  if (state === "ready") return <Pill tone="good" icon={Check}>{t("已开启", "On")}</Pill>;
  if (state === "unavailable") return <Pill>{t("不可用", "Unavailable")}</Pill>;
  return <>{children}</>;
}

function IdentityStep({ back, next }: { back: () => void; next: () => void }) {
  const { t } = useApp();
  const { identity, setIdentity } = useIdentity();
  return <div className="cx-stack">
    <Card label={t("身份与恢复口令", "Identity")}>
      <div className="cx-card-head"><span className="cx-card-icon"><KeyRound size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("你的身份", "Your identity")}{identity && <span className="cx-mono"> · {identity.code}</span>}</h3>
        <p className="cx-muted">{t("不需要注册账号：这台设备已经创建了你的身份，之后配对的设备会加入同一身份。再设置一个恢复口令：设备丢失或被盗时，用它移除那台设备。口令不保存在任何设备上。", "No account needed: this device already created your identity, and devices you pair join it. Set a recovery passphrase too: if a device is lost or stolen, it removes that device. The passphrase is never stored on any device.")}</p></div></div>
      <div className="cx-setup-safety-note">
        <ShieldCheck size={16} aria-hidden="true" />
        <p className="cx-muted cx-small">{t(
          "安全机制默认生效：每台设备可独立设置 Shell、文件传输、远程桌面与 Computer Use 的访问策略（允许 / 每次询问 / 关闭），高风险操作支持跨设备远程审批，并保留完整操作审计记录。",
          "Built-in governance: configure Allow, Ask, or Off independently per device for Shell, file transfer, remote desktop, and Computer Use, with remote approval for sensitive actions and full audit logs.",
        )}</p>
      </div>
      {identity?.recovery ? <p className="cx-muted" style={{ marginTop: 12 }}><Check size={14} aria-hidden="true" /> {identity.recovery_kind === "passphrase" ? t("已设置恢复口令。", "A recovery passphrase is set.") : t("已设置恢复码。", "A recovery code is set.")}</p>
        : identity && <RecoveryCreator onCreated={setIdentity} />}
      <div className="cx-actions" style={{ marginTop: 16 }}>
        <button className="cx-btn" onClick={back}>{t("上一步", "Back")}</button>
        <button className="cx-btn primary" onClick={next}>{identity?.recovery ? t("下一步", "Next") : t("暂不设置，下一步", "Skip for now")}</button>
      </div>
    </Card>
  </div>;
}
