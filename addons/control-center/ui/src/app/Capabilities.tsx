import { Check, CircleAlert, Download, ExternalLink, Globe, Play, RefreshCw, ShieldAlert, ShieldCheck, Square } from "lucide-react";
import { useCallback, useEffect, useState } from "react";
import { Link } from "react-router-dom";
import { notAvailable, type Capabilities as CapabilityList, type Capability, type CapabilityAction, type InstallPlan, type PermissionState } from "../personal/api";
type CapabilityPermission = Capability["permissions"][number];
import { ask } from "../confirm";
import { useApp } from "./store";
import { AccessLevels } from "../access/Access";
import { inShell, shellCall } from "./shell";
import { Alert, capabilityIcons, Card, Empty, Loading, localizeMessage, Pill, providerName, Sheet, Switch, type Translate } from "./ui";

const order = ["terminal", "desktop", "computer", "browser"];
function describe(id: string, t: Translate) {
  return ({
    terminal: [t("终端", "Terminal"), t("你的其他设备和 Agent 可以在这里打开持久终端会话。", "Your other devices and agents can open persistent terminal sessions here.")],
    desktop: [t("远程桌面", "Remote desktop"), t("通过内嵌 TailRemote（WebRTC 硬件加速）或 Selkies 共享这块屏幕，在其他设备上低延迟查看和操作。", "Share this screen via embedded TailRemote (hardware WebRTC) or Selkies for low-latency remote viewing and control.")],
    computer: ["Computer Use", t("让 Agent 看到屏幕并使用鼠标和键盘，每次会话都需要你确认。", "Let agents see the screen and use the mouse and keyboard. Each session asks you first.")],
    browser: [t("浏览器", "Browser"), t("让 Agent 使用你正在用的 Chrome（保留登录状态，每次连接 Chrome 会请你允许），或一个独立配置的托管浏览器。", "Let agents use the Chrome you already use (signed in; Chrome asks you to allow each connection), or a separate managed browser.")],
  } as Record<string, string[]>)[id] || [id, ""];
}
export function permissionName(id: string, t: Translate) {
  return ({ screen_recording: t("屏幕录制", "Screen Recording"), accessibility: t("辅助功能", "Accessibility") } as Record<string, string>)[id] || id;
}
export function permissionDetail(id: string, t: Translate) {
  return ({
    screen_recording: t("远程查看本机桌面与截屏所需（系统设置开启后，需重启 Cranibox 生效）", "Needed to view this screen remotely and capture screenshots (restart Cranibox after enabling)"),
    accessibility: t("远程鼠标、键盘控制与快捷键所需（系统设置开启后立即生效）", "Needed for remote mouse, keyboard and shortcut control (takes effect immediately)"),
  } as Record<string, string>)[id] || "";
}
const permissionTone: Record<PermissionState, string> = { granted: "good", denied: "bad", unknown: "warn", not_required: "" };
export function permissionState(state: PermissionState, t: Translate) {
  return { granted: t("已授权", "Granted"), denied: t("未授权", "Not granted"), unknown: t("待检测", "Unknown"), not_required: t("无需授权", "Not required") }[state] || state;
}
function platformName(platform: string) {
  return ({ macos: "macOS", darwin: "macOS", linux: "Linux", windows: "Windows" } as Record<string, string>)[platform.toLowerCase()] || platform;
}

export function RestartAppButton({ disabled, variant = "", label }: { disabled?: boolean; variant?: string; label?: string }) {
  const { t } = useApp();
  const [open, setOpen] = useState(false), [restarting, setRestarting] = useState(false), [error, setError] = useState("");
  if (!inShell()) return null;
  async function restartApp() {
    setRestarting(true); setError("");
    try { await shellCall("restart"); }
    catch (problem) { setError(problem instanceof Error ? problem.message : String(problem)); setRestarting(false); }
  }
  return <>
    <button className={"cx-btn small " + variant} disabled={disabled || restarting} onClick={() => setOpen(true)}>
      <RefreshCw size={14} aria-hidden="true" />{label || t("重启 Cranibox", "Restart Cranibox")}
    </button>
    {open && <Sheet t={t} title={t("重启 Cranibox？", "Restart Cranibox?")} onClose={() => { if (!restarting) setOpen(false); }}>
      <p>{t("这会暂时断开此设备的会话，并重新打开应用以使 macOS「屏幕录制」权限生效。", "This temporarily disconnects this device's sessions and reopens Cranibox so macOS Screen Recording permissions take effect.")}</p>
      {error && <Alert>{error}</Alert>}
      <div className="cx-actions">
        <button className="cx-btn" disabled={restarting} onClick={() => setOpen(false)}>{t("取消", "Cancel")}</button>
        <button className="cx-btn primary" disabled={restarting} onClick={() => void restartApp()}>{restarting ? t("正在重启…", "Restarting…") : t("立即重启", "Restart now")}</button>
      </div>
    </Sheet>}
  </>;
}

/** Interactive macOS TCC permission checklist shared by Capabilities and first-run Setup. */
export function MacPermissionsChecklist({
  permissions,
  busy,
  isCraniboxApp,
  canRequest,
  canOpenSettings,
  canReset,
  onRequest,
  onOpenSettings,
  onReset,
  compact = false,
}: {
  permissions: CapabilityPermission[];
  busy: boolean;
  isCraniboxApp: boolean;
  canRequest: boolean;
  canOpenSettings: boolean;
  canReset: boolean;
  onRequest: (permission?: string) => Promise<void>;
  onOpenSettings: (permission?: string) => Promise<void>;
  onReset: () => Promise<void>;
  compact?: boolean;
}) {
  const { t } = useApp();
  const missing = permissions.filter(p => p.state === "denied" || p.state === "unknown");
  const screenMissing = missing.some(p => p.id === "screen_recording");
  return <>
    <div className="cx-perm-list">
      {permissions.map(permission => {
        const isMissing = permission.state === "denied" || permission.state === "unknown";
        return <div className={"cx-perm-row" + (isMissing ? " missing" : "")} key={permission.id}>
          <div className="cx-grow">
            <strong>{permissionName(permission.id, t)}</strong>
            <small>{permissionDetail(permission.id, t)}</small>
          </div>
          <Pill tone={permissionTone[permission.state]} icon={permission.state === "granted" ? Check : undefined}>{permissionState(permission.state, t)}</Pill>
          {isMissing && (canRequest || canOpenSettings) && (
            <button
              className="cx-btn small primary"
              disabled={busy}
              onClick={() => void (canRequest ? onRequest(permission.id) : onOpenSettings(permission.id))}
            >
              <ExternalLink size={13} aria-hidden="true" />{t("去开启", "Enable")}
            </button>
          )}
        </div>;
      })}
    </div>
    {missing.length > 0 && <>
      {!compact && <ol className="cx-perm-guide">
        {isCraniboxApp ? <>
          <li>{t("点击上方「去开启」，在 macOS「系统设置 → 隐私与安全性」中打开 Cranibox 开关（如列表里没有，点左下角「+」从「应用程序」选择 Cranibox）。", "Click Enable above and turn on Cranibox in System Settings → Privacy & Security (if not listed, click + and choose Cranibox from Applications).")}</li>
          <li>{t("如果之前重装/升级过版本，开关看起来是开的但仍显示未授权，请点下方「重置授权记录」清除旧签名缓存后再开启。", "If switches look enabled after reinstalling or upgrading but still show Not granted, click Reset permission records to clear the stale signature entry, then grant again.")}</li>
          <li>{t("「辅助功能」开启后立即生效；「屏幕录制」开启后请点下方「重启 Cranibox」使其生效（仅关闭窗口不会退出应用）。", "Accessibility applies immediately; after enabling Screen Recording, click Restart Cranibox below (closing the window keeps it running in the menu bar).")}</li>
        </> : <>
          <li>{t("在 macOS 系统设置中为 CuaDriver 打开「屏幕录制」和「辅助功能」。", "Enable Screen Recording and Accessibility for CuaDriver in macOS System Settings.")}</li>
          <li>{t("完成后停止并重新启动驱动，再点击「重新检测」。", "Then stop and start the driver and click Check again.")}</li>
        </>}
      </ol>}
      <div className="cx-actions">
        {canRequest && missing.length > 1 && (
          <button className="cx-btn small primary" disabled={busy} onClick={() => void onRequest()}>
            <ShieldCheck size={14} aria-hidden="true" />{t("一键请求全部权限", "Request all")}
          </button>
        )}
        {isCraniboxApp && screenMissing && (
          <RestartAppButton disabled={busy} variant={missing.length === 1 ? "primary" : ""} label={t("重启 Cranibox 使权限生效", "Restart Cranibox to apply")} />
        )}
        {canReset && (
          <button className="cx-btn small" disabled={busy} onClick={async () => {
            if (await ask(t("清除 macOS 中 Cranibox 旧的「屏幕录制」和「辅助功能」授权记录，并重新拉起系统设置？其他应用的权限不受影响。", "Reset macOS Screen Recording and Accessibility records for Cranibox and reopen System Settings? Other apps are not affected."))) {
              void onReset();
            }
          }}>
            <RefreshCw size={14} aria-hidden="true" />{t("重置授权记录", "Reset permission records")}
          </button>
        )}
      </div>
    </>}
  </>;
}

export function Capabilities() {
  const { t, api } = useApp();
  const [data, setData] = useState<CapabilityList | null>(null), [state, setState] = useState<"loading" | "ready" | "unsupported" | "error">("loading");
  const [error, setError] = useState(""), [pending, setPending] = useState(""), [plan, setPlan] = useState<{ id: string; plan: InstallPlan } | null>(null);
  const load = useCallback(async () => {
    try { setData(await api.call<CapabilityList>("GET", "/capabilities")); setState("ready"); setError(""); }
    catch (problem) { if (notAvailable(problem)) setState("unsupported"); else { setError(problem instanceof Error ? problem.message : String(problem)); setState(current => current === "ready" ? current : "error"); } }
  }, [api]);
  useEffect(() => { void load(); }, [load]);

  // Refresh immediately when returning from macOS System Settings, and poll while permissions are missing.
  const hasMissingPerms = Boolean(data?.items.some(item => item.permissions.some(p => p.state === "denied" || p.state === "unknown")));
  useEffect(() => {
    const onFocus = () => { if (!document.hidden) void load(); };
    window.addEventListener("focus", onFocus);
    document.addEventListener("visibilitychange", onFocus);
    const timer = hasMissingPerms ? setInterval(() => { if (!document.hidden) void load(); }, 2500) : null;
    return () => {
      window.removeEventListener("focus", onFocus);
      document.removeEventListener("visibilitychange", onFocus);
      if (timer) clearInterval(timer);
    };
  }, [load, hasMissingPerms]);

  async function act(item: Capability, action: CapabilityAction, body?: unknown) {
    setPending(item.id + ":" + action); setError("");
    try {
      const value = await api.call<Capability | InstallPlan>("POST", "/capabilities/" + encodeURIComponent(item.id) + "/" + action, body ?? {});
      if (action === "install_plan") setPlan({ id: item.id, plan: value as InstallPlan });
      else if (value && typeof value === "object" && "id" in value) setData(current => current && { ...current, items: current.items.map(entry => entry.id === item.id ? value as Capability : entry) });
      else await load();
      if (action === "install") setPlan(null);
      if (action === "request_permissions" || action === "reset_permissions") void load();
    } catch (problem) { setError(localizeMessage(problem instanceof Error ? problem.message : String(problem), t)); }
    finally { setPending(""); }
  }
  if (state === "loading") return <Loading label={t("正在检测本机能力…", "Checking this device's capabilities…")} />;
  if (state === "unsupported") return <Empty icon={ShieldCheck} title={t("这个节点还不支持能力管理", "Capability management is not available on this node yet")}
    actions={<><Link className="cx-btn" to="/desktop">{t("桌面共享设置", "Desktop sharing settings")}</Link><Link className="cx-btn" to="/nodes">{t("网络", "Network")}</Link></>}>
    {t("更新 Cranibox 后，可以在这里统一安装、授权和共享终端、桌面、Computer Use 与浏览器。在此之前，请使用以下页面。", "After updating Cranibox you can install, authorize and share terminal, desktop, Computer Use and browser here. Until then, use these pages.")}</Empty>;
  if (state === "error" && !data) return <Alert action={<button className="cx-btn small" onClick={() => void load()}>{t("重试", "Retry")}</button>}>{error}</Alert>;
  const items = [...(data?.items || [])].sort((a, b) => (order.indexOf(a.id) + 1 || 99) - (order.indexOf(b.id) + 1 || 99));
  return <>
    <Card label={t("访问", "Access")}><h2>{t("谁可以使用这台设备", "Who may use this device")}</h2><p className="cx-muted cx-small">{t("每台设备一个级别；点设备名可以逐项设置。", "One level per device; open a device to set items one by one.")}</p><AccessLevels /></Card>
    <h2 className="cx-section-title">{t("这台设备能提供什么", "What this device can provide")}</h2>
    <div className="cx-between" style={{ marginBottom: 16 }}>
      <p className="cx-muted">{t("运行环境：", "Platform: ")}<strong>{platformName(data?.platform || "")}</strong>{t("。一项能力要被其他设备用到，需要两件事：在下面共享它，并在上面给那台设备相应的访问级别。", ". For another device to use a capability, two things are needed: share it below, and give that device an access level above.")}</p>
      <button className="cx-btn" onClick={() => void load()}><RefreshCw size={15} aria-hidden="true" />{t("重新检测", "Check again")}</button>
    </div>
    {data?.platform === "macos" && hasMissingPerms && (
      <Alert tone="warn" action={<RestartAppButton variant="primary" />}>
        {t("检测到这台 Mac 缺少系统权限（屏幕录制或辅助功能）。请在下方「远程桌面」卡片中点击「去开启」，完成授权后重启 Cranibox。", "This Mac is missing system permissions (Screen Recording or Accessibility). Click Enable in the Remote desktop card below, then restart Cranibox.")}
      </Alert>
    )}
    {error && <Alert>{error}</Alert>}
    <div className="cx-grid two">{items.map(item => <CapabilityCard key={item.id} item={item} pending={pending} act={act} />)}</div>
    {plan && <InstallPlanSheet plan={plan.plan} busy={!!pending} t={t} onClose={() => setPlan(null)}
      onRun={() => { const item = data?.items.find(entry => entry.id === plan.id); if (item) void act(item, "install", { plan_id: plan.plan.plan_id }); }} />}
  </>;
}

/** The commands, source and expiry of an install plan, reviewed before it runs. */
export function InstallPlanSheet({ plan, busy, t, onClose, onRun }: { plan: InstallPlan; busy: boolean; t: Translate; onClose: () => void; onRun: () => void }) {
  return <Sheet title={t("审阅安装方案", "Review the install plan")} t={t} onClose={onClose}>
    <p className="cx-muted">{t("以下命令会在本机执行一次。请确认来源可信后再继续。", "These commands run once on this device. Continue only if you trust their source.")}</p>
    <div className="cx-plan"><pre aria-label={t("安装命令", "Install commands")}>{plan.commands.join("\n")}</pre>
      {plan.url && <p className="cx-small">{t("来源：", "Source: ")}<span className="cx-mono">{plan.url}</span></p>}
      {plan.expires_at && <p className="cx-small cx-muted">{t("方案有效期至 ", "Plan valid until ")}{new Date(plan.expires_at * 1000).toLocaleTimeString()}</p>}</div>
    <div className="cx-actions"><button className="cx-btn" onClick={onClose}>{t("取消", "Cancel")}</button>
      <button className="cx-btn primary" disabled={busy} onClick={onRun}><Download size={15} aria-hidden="true" />{t("执行安装", "Run install")}</button></div>
  </Sheet>;
}

function CapabilityCard({ item, pending, act }: { item: Capability; pending: string; act: (item: Capability, action: CapabilityAction, body?: unknown) => Promise<void> }) {
  const { t } = useApp();
  const [title, detail] = describe(item.id, t), Icon = capabilityIcons[item.id] || ShieldCheck;
  const busy = pending.startsWith(item.id + ":"), has = (action: CapabilityAction) => item.actions.includes(action);
  const missing = item.permissions.filter(permission => permission.state === "denied" || permission.state === "unknown");
  const ready = item.provider.installed && item.provider.running && !missing.length;
  const isCraniboxApp = item.provider.kind === "tailremote" || item.provider.kind === "cua-embedded";
  return <Card className="cx-cap-card" label={title}>
    <div className="cx-card-head"><span className={"cx-card-icon " + (ready ? "" : "muted")}><Icon size={20} aria-hidden="true" /></span>
      <div className="cx-grow"><h3>{title}</h3><p className="cx-muted cx-small">{detail}</p></div>
      <Pill tone={ready ? (item.sharing.enabled ? "good" : "accent") : "warn"} icon={missing.length > 0 ? ShieldAlert : undefined}>
        {ready ? (item.sharing.enabled ? t("已共享", "Shared") : t("就绪", "Ready")) : !item.provider.installed ? t("未安装", "Not installed") : missing.length > 0 ? t("需要授权", "Needs permission") : t("未运行", "Not running")}
      </Pill></div>
    <div className="cx-cap-section"><h4>{t("提供者", "Provider")}</h4>
      <div className="cx-between"><div><strong>{providerName(item.provider.kind, t)}</strong>{item.provider.version && <span className="cx-muted cx-small"> · {item.provider.version}</span>}
        {item.provider.detail && <p className="cx-muted cx-small">{localizeMessage(item.provider.detail, t)}</p>}</div>
        <div className="cx-actions"><Pill tone={item.provider.installed ? "good" : ""}>{item.provider.installed ? t("已安装", "Installed") : t("未安装", "Not installed")}</Pill>{item.provider.installed && <Pill tone={item.provider.running ? "good" : ""}>{item.provider.running ? t("运行中", "Running") : t("已停止", "Stopped")}</Pill>}</div></div>
      <div className="cx-actions">
        {has("install_plan") && <button className="cx-btn small primary" disabled={busy} onClick={() => void act(item, "install_plan")}><Download size={14} aria-hidden="true" />{t("安装…", "Install…")}</button>}
        {has("start") && <button className="cx-btn small" disabled={busy} onClick={() => void act(item, "start")}><Play size={14} aria-hidden="true" />{t("启动", "Start")}</button>}
        {has("stop") && <button className="cx-btn small" disabled={busy} onClick={() => void act(item, "stop")}><Square size={14} aria-hidden="true" />{t("停止", "Stop")}</button>}
        {has("use_profile") && <button className="cx-btn small primary" disabled={busy} onClick={() => void act(item, "use_profile")}><Globe size={14} aria-hidden="true" />{t("使用我的 Chrome（保留登录）", "Use my Chrome (signed in)")}</button>}
        {item.id === "browser" && has("open_settings") && <button className="cx-btn small" disabled={busy} onClick={() => void act(item, "open_settings")}><ExternalLink size={14} aria-hidden="true" />{t("打开远程调试设置", "Open remote debugging setting")}</button>}
        {has("refresh") && <button className="cx-btn small ghost" disabled={busy} onClick={() => void act(item, "refresh")}><RefreshCw size={14} aria-hidden="true" />{t("刷新", "Refresh")}</button>}
      </div></div>
    {item.id === "browser" && item.sharing.mode === "profile" && <p className="cx-muted cx-small">{t("Agent 使用你正在用的 Chrome；每次连接 Chrome 会弹窗请你允许。", "Agents use the Chrome you are signed in to; Chrome asks you to allow each connection.")}</p>}
    {item.permissions.length > 0 && <div className="cx-cap-section">
      <div className="cx-between">
        <h4>{t("系统权限", "System permissions")}</h4>
        {missing.length === 0 && <Pill tone="good" icon={Check}>{t("全部就绪", "All granted")}</Pill>}
      </div>
      <MacPermissionsChecklist
        permissions={item.permissions}
        busy={busy}
        isCraniboxApp={isCraniboxApp}
        canRequest={has("request_permissions")}
        canOpenSettings={has("open_settings")}
        canReset={has("reset_permissions")}
        onRequest={permission => act(item, "request_permissions", permission ? { permission } : {})}
        onOpenSettings={permission => act(item, "open_settings", permission ? { permission } : {})}
        onReset={() => act(item, "reset_permissions")}
      />
    </div>}
    <div className="cx-cap-section"><h4>{t("共享", "Sharing")}</h4>
      <Switch label={t("共享这项能力", "Share this capability")} detail={item.sharing.enabled && item.sharing.address ? <span className="cx-mono">{item.sharing.address}</span> : undefined}
        checked={item.sharing.enabled} disabled={busy || !(item.sharing.enabled ? has("disable") : has("enable"))} onChange={on => void act(item, on ? "enable" : "disable")} />
    </div>
    {item.error && missing.length === 0 && <p className="cx-error" role="alert"><CircleAlert size={14} aria-hidden="true" /> {localizeMessage(item.error, t)}</p>}
  </Card>;
}
