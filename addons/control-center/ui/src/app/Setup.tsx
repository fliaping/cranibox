import { ArrowRight, Check, CircleAlert, FolderSync, Globe, KeyRound, Monitor, MonitorUp, MousePointerClick, Plus, Power, ShieldCheck, Sparkles, SquareTerminal } from "lucide-react";
import { useCallback, useState, type ReactNode } from "react";
import { useNavigate, useSearchParams } from "react-router-dom";
import type { Capabilities, Capability, CapabilityAction, InstallPlan } from "../personal/api";
import { InstallPlanSheet, macProvider, MacPermissionsChecklist, pendingPermission, usePermissionRefresh } from "./Capabilities";
import { canExtendToDevice, openExtendScreen } from "./ExtendScreen";
import { useIdentity } from "./Network";
import { RecoveryCreator } from "./Identity";
import { inShell, shellCall, type ShellStatus } from "./shell";
import { savePreferences, store, useApp } from "./store";
import { Alert, Card, DeviceIcon, formatDeviceLabel, isThis, localizeMessage, Pill, type Translate } from "./ui";

type Step = "devices" | "permissions" | "identity";
const steps: Step[] = ["devices", "permissions", "identity"];
type Row = { id: string; icon: typeof Monitor; title: string; detail: string; state: "ready" | "todo" | "manual" | "unavailable"; note?: string; fix?: () => Promise<void> };
type GuideCard = {
  id: string;
  icon: typeof Monitor;
  title: string;
  summary: string;
  where: string;
  actionLabel: string;
  wide?: boolean;
  onAction: () => void;
};

function parseStep(raw: string | null): Step {
  return raw === "permissions" || raw === "identity" ? raw : "devices";
}

/** First launch: connect devices and understand where everything lives first, then permissions and safety backup. */
export function SetupGuide() {
  const { t, api, setPairing, thisDevice } = useApp();
  const navigate = useNavigate();
  const [params, setParams] = useSearchParams();
  const step = parseStep(params.get("step"));
  const setStep = (next: Step) => {
    setParams(next === "devices" ? {} : { step: next }, { replace: true });
  };
  const finish = async (target = "/app/home", after?: () => void) => {
    store("cranibox.onboarded", "1");
    navigate(target, { replace: true });
    await savePreferences(api, { onboarded: true });
    after?.();
  };
  const labels: Record<Step, string> = {
    devices: t("设备互联与上手", "Connect & get started"),
    permissions: t("本机权限与能力", "Capabilities & permissions"),
    identity: t("身份与安全备份", "Identity & safety"),
  };
  return <div className="cx-setup">
    <div className="cx-page-head"><div><h1>{t("欢迎使用 CraniBox", "Welcome to CraniBox")}</h1>
      <p>{t("把你的电脑、服务器和手机连成私有加密网络：远程桌面、无线扩展副屏、传文件，并安全地让 AI Agent 跨设备干活。", "Connect your computers, servers, and phones into a private encrypted network for remote desktop, wireless extended screens, file transfer, and safe AI agent automation.")}{thisDevice ? " · " + formatDeviceLabel(thisDevice.name, thisDevice.node_id, t).label : ""}</p></div>
      <div className="cx-actions"><button className="cx-btn ghost" onClick={() => void finish()}>{t("跳过向导", "Skip setup")}</button></div></div>
    <ol className="cx-steps" aria-label={t("设置步骤", "Setup steps")}>
      {steps.map((item, index) => <li key={item} aria-current={item === step ? "step" : undefined} className={steps.indexOf(step) > index ? "done" : ""}>
        <button onClick={() => setStep(item)}><span>{steps.indexOf(step) > index ? <Check size={14} aria-hidden="true" /> : index + 1}</span>{labels[item]}</button></li>)}
    </ol>
    {step === "devices" && <DevicesStep next={() => setStep("permissions")} openPairing={() => setPairing(true)} jump={finish} />}
    {step === "permissions" && <PermissionsStep back={() => setStep("devices")} next={() => setStep("identity")} />}
    {step === "identity" && <IdentityStep back={() => setStep("permissions")} finish={() => finish("/app/home")} />}
  </div>;
}

function DevicesStep({ next, openPairing, jump }: {
  next: () => void;
  openPairing: () => void;
  jump: (target: string, after?: () => void) => Promise<void>;
}) {
  const { t, devices } = useApp();
  const peers = devices
    .filter(device => !isThis(device))
    .sort((a, b) => Number(b.online) - Number(a.online) || (a.name || "").localeCompare(b.name || ""));
  const onlinePeers = peers.filter(device => device.online);
  const extendablePeer =
    onlinePeers.find(d => d.caps.physical_display === true)
    || onlinePeers.find(canExtendToDevice);
  const shortcut = /Mac|iPhone|iPad/.test(navigator.platform) ? "⌘K" : "Ctrl K";

  const guides: GuideCard[] = [
    {
      id: "remote-desktop",
      icon: Monitor,
      title: t("远程桌面", "Remote desktop"),
      summary: t(
        "像坐在电脑前一样低延迟操控另一台电脑；远控时默认开启隐私黑屏防窥，断开自动锁屏。",
        "Control another computer smoothly from anywhere. Privacy blackout protects the remote screen by default and locks automatically on disconnect.",
      ),
      where: t("左侧「设备」→ 点目标电脑的「桌面」", "Sidebar → Devices → click Desktop on a computer"),
      actionLabel: t("去设备页", "Open Devices"),
      onAction: () => void jump("/app/devices"),
    },
    {
      id: "extend-screen",
      icon: MonitorUp,
      title: t("无线扩展屏幕", "Wireless extended screen"),
      summary: t(
        "把另一台带显示器的电脑变成你的无线副屏；本机保持正常亮屏，鼠标滑出边缘直接跨屏。",
        "Turn another computer with a physical monitor into a wireless second screen. Your main display stays active and your mouse slides right across.",
      ),
      where: t("左侧「设备」→「本机」行点击「扩展屏幕」", "Sidebar → Devices → click Extend screen on this device"),
      actionLabel: extendablePeer ? t("立即扩展屏幕", "Extend screen now") : t("去设备页", "Open Devices"),
      onAction: () => void jump("/app/devices", extendablePeer ? () => openExtendScreen(extendablePeer.node_id) : undefined),
    },
    {
      id: "agent-shell",
      icon: SquareTerminal,
      title: t("Agent Shell 与跨机终端", "Agent Shell & remote terminals"),
      summary: t(
        "随时打开任意设备的持久化终端，也可让 Claude Code、Codex 等 AI Agent 跨机器执行命令与协作开发。",
        "Open persistent terminals on any paired machine, or let AI agents like Claude Code and Codex run commands and work across your devices.",
      ),
      where: t("左侧「工作台 / Agent 中心」或设备页「终端」", "Sidebar → Home / Agents, or Terminal on any device"),
      actionLabel: t("打开工作台", "Open Home"),
      onAction: () => void jump("/app/home"),
    },
    {
      id: "file-transfer",
      icon: FolderSync,
      title: t("点对点加密文件传输", "Encrypted peer file transfer"),
      summary: t(
        "电脑之间直接互传大文件和项目目录，不经第三方网盘；AI Agent 也能在授权范围内跨机读写文件。",
        "Send large files and folders directly between devices over end-to-end encryption without cloud storage; authorized agents can also sync files across machines.",
      ),
      where: t("左侧「设备」→ 目标设备 →「文件」（支持拖拽）", "Sidebar → Devices → pick a device → Files (drag & drop)"),
      actionLabel: t("打开传输中心", "Open Transfers"),
      onAction: () => void jump("/app/transfers"),
    },
    {
      id: "approval-audit",
      icon: ShieldCheck,
      title: t("审批审核与权限隔离", "Approvals & access governance"),
      summary: t(
        "每台设备、每项能力（Shell / 文件 / 桌面 / Computer Use）都能单独设置「允许 / 每次询问 / 关闭」。敏感操作会推送到主力机等你审批，并保留完整操作记录。",
        "Control Shell, file transfer, remote desktop, and Computer Use per device with Allow, Ask, or Off. Sensitive requests wait for your approval — even remotely from your main device — with full audit logs.",
      ),
      where: t("左侧「待办」查看审批与记录 · 「设置 → 能力与权限」改策略", "Sidebar → Inbox for approvals & logs · Settings → Capabilities for policies"),
      actionLabel: t("查看待办", "Open Inbox"),
      wide: true,
      onAction: () => void jump("/app/inbox"),
    },
  ];

  return <div className="cx-stack">
    <Card label={t("第一步：把设备连起来", "Step 1: Connect your devices")}>
      <div className="cx-card-head">
        <span className="cx-card-icon"><Plus size={20} aria-hidden="true" /></span>
        <div className="cx-grow">
          <div className="cx-setup-connect-title">
            <h3>{t("把你的其他设备连进来", "Connect your other devices")}</h3>
            {peers.length > 0
              ? <Pill tone={onlinePeers.length > 0 ? "good" : undefined}>{t(`已配对 ${peers.length} 台 · ${onlinePeers.length} 台在线`, `${peers.length} paired · ${onlinePeers.length} online`)}</Pill>
              : <Pill>{t("还没有连接其他设备", "No other device paired yet")}</Pill>}
          </div>
          <p className="cx-muted">{t(
            "无需注册账号。在另一台电脑、服务器或手机上安装 CraniBox，点击下方按钮生成二维码或配对链接（或直接填服务器地址），几秒钟就能自动直连互通。",
            "No account needed. Install CraniBox on another computer, server, or phone, then click below to create a QR code or pairing link — or enter a server address. Your devices connect directly within seconds.",
          )}</p>
        </div>
      </div>
      {peers.length > 0 && <div className="cx-setup-peer-chips" aria-label={t("已配对设备", "Paired devices")}>
        {peers.slice(0, 6).map(device => <span key={device.node_id} className="cx-setup-peer-chip">
          <DeviceIcon device={device} size={14} />
          <span>{formatDeviceLabel(device.name, device.node_id, t).label}</span>
          <i className={"cb-dot " + (device.online ? "on" : "")} aria-hidden="true" />
        </span>)}
      </div>}
      <div className="cx-actions" style={{ marginTop: 14 }}>
        <button className="cx-btn primary" onClick={openPairing}>
          <Plus size={15} aria-hidden="true" />
          {peers.length === 0 ? t("添加设备（扫码 / 链接）", "Add device (QR / link)") : t("继续添加设备", "Add another device")}
        </button>
      </div>
    </Card>

    <section className="cx-setup-features-wrap" aria-label={t("核心功能与入口", "Core capabilities")}>
      <div className="cx-setup-features-head">
        <strong>{t("连好后怎么用？核心功能与入口一览", "What you can do & where to find it")}</strong>
        <span className="cx-muted cx-small">{t(`任何页面按 ${shortcut} 都能直接搜设备或功能`, `Press ${shortcut} anywhere to jump to any device or action`)}</span>
      </div>
      <div className="cx-setup-features">
        {guides.map(item => <div key={item.id} className={"cx-setup-feature" + (item.wide ? " wide" : "")}>
          <div className="cx-setup-feature-top">
            <span className="cx-card-icon"><item.icon size={17} aria-hidden="true" /></span>
            <strong>{item.title}</strong>
          </div>
          <p className="cx-muted">{item.summary}</p>
          <div className="cx-setup-feature-foot">
            <span className="cx-setup-where"><strong>{t("入口", "Where")}</strong>{item.where}</span>
            <button className="cx-btn small ghost" onClick={item.onAction}>{item.actionLabel} <ArrowRight size={13} aria-hidden="true" /></button>
          </div>
        </div>)}
      </div>
    </section>

    <div className="cx-actions cx-setup-foot">
      <button className="cx-btn primary" onClick={next}>{t("下一步", "Next")}</button>
    </div>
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
      detail: t("允许其他设备远程查看/控制这台电脑，或把这台电脑设为扩展屏；自带隐私黑屏与跨屏移窗。", "Let your other devices remotely control this screen or use it with wireless extended display, including privacy blackout and cross-screen window moving."),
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

function PermissionsStep({ back, next }: { back: () => void; next: () => void }) {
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
    <div className="cx-card-head cx-setup-head"><span className="cx-card-icon"><ShieldCheck size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("让其他设备和 Agent 也能访问这台电脑", "Let other devices & agents access this device")}</h3>
      <p className="cx-muted">{t("如果只想用这台电脑去控制别的机器，可先点下方「下一步」跳过；想双向互通（被远控、扩展屏或给 Agent 使用），点「全部开启」即可。Shell 终端与文件传输默认就绪。", "If you only control other machines from here, you can skip ahead. To also let other devices or agents access this computer, click Turn on all. Shell terminals and file transfer are ready by default.")}</p></div>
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
    <div className="cx-actions cx-setup-foot">
      <button className="cx-btn" onClick={back}>{t("上一步", "Back")}</button>
      <button className="cx-btn primary" onClick={next}>{t("下一步", "Next")}</button>
    </div>
    {plan && <InstallPlanSheet plan={plan} busy={!!busy} t={t} onClose={() => setPlan(null)} onRun={() => void runInstall(plan)} />}
  </section>;
}
function SetupState({ state, t, children }: { state: Row["state"]; t: Translate; children: ReactNode }) {
  if (state === "ready") return <Pill tone="good" icon={Check}>{t("已开启", "On")}</Pill>;
  if (state === "unavailable") return <Pill>{t("不可用", "Unavailable")}</Pill>;
  return <>{children}</>;
}

function IdentityStep({ back, finish }: { back: () => void; finish: () => Promise<void> }) {
  const { t } = useApp();
  const { identity, setIdentity } = useIdentity();
  return <div className="cx-stack">
    <Card label={t("身份与恢复口令", "Identity")}>
      <div className="cx-card-head"><span className="cx-card-icon"><KeyRound size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("你的身份", "Your identity")}{identity && <span className="cx-mono"> · {identity.code}</span>}</h3>
        <p className="cx-muted">{t("不需要注册账号：这台设备已经创建了你的加密身份，所有配对设备自动加入同一身份并同步模型订阅。建议设一个恢复口令——万一某台电脑丢失，可以用它一键移除那台设备（口令不上传、不保存在任何设备上）。", "No account needed: this device created your encrypted identity, and paired devices join it automatically and share model subscriptions. Set an optional recovery passphrase so you can remove a lost or stolen device anytime (never uploaded or stored on any device).")}</p></div></div>
      <div className="cx-setup-safety-note">
        <ShieldCheck size={16} aria-hidden="true" />
        <p className="cx-muted cx-small">{t(
          "安全机制默认生效：每台设备的 Shell、文件传输、远程桌面与 Computer Use 均可独立设为「允许 / 每次询问 / 关闭」，高风险操作会在「待办」等你审批并保留完整审计记录。",
          "Built-in governance: configure Allow, Ask, or Off independently per device for Shell, file transfer, remote desktop, and Computer Use, with approval prompts in Inbox and full audit logs.",
        )}</p>
      </div>
      {identity?.recovery ? <p className="cx-muted" style={{ marginTop: 12 }}><Check size={14} aria-hidden="true" /> {identity.recovery_kind === "passphrase" ? t("已设置恢复口令。", "A recovery passphrase is set.") : t("已设置恢复码。", "A recovery code is set.")}</p>
        : identity && <RecoveryCreator onCreated={setIdentity} />}
      <div className="cx-actions" style={{ marginTop: 16 }}>
        <button className="cx-btn" onClick={back}>{t("上一步", "Back")}</button>
        <button className="cx-btn primary" onClick={() => void finish()}>{identity?.recovery ? t("完成并进入工作台", "Finish & open Home") : t("暂不设置，完成向导", "Skip & finish")}</button>
      </div>
    </Card>
  </div>;
}
