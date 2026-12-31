import { inAndroidApp, inShell } from "./shell";
import { DesktopButton } from "./DesktopButton";
import { openExtendScreen } from "./ExtendScreen";
import { useOpenDesktop } from "./useOpenDesktop";
import { Files } from "./Files";
import { Folder, LayoutGrid, ShieldCheck, History, Monitor, MonitorUp, Plug, SquareTerminal, Trash2, Users } from "lucide-react";
import { useState } from "react";
import { Link, Navigate, useNavigate, useParams } from "react-router-dom";
import { AccessLog, DeviceAccess } from "../access/Access";
import { DesktopViewer } from "../desktop/DesktopViewer";
import { BrowserTargetPanel } from "../devices/BrowserTargetPanel";
import type { DirectClient } from "../devices/DirectDevicesView";
import { type Device } from "../personal/api";
import { useTerminalWindow } from "../terminal/TerminalWindowContext";
import { request } from "../workspace";
import { devicePath, since } from "./Home";
import { RenameDevice } from "./RenameDevice";
import { relationLabel, relationOf, relationSentence, relationTones } from "./relations";
import { useApp } from "./store";
import { useTerminalNode } from "./targets";
import { UpdatePanel } from "./UpdatePanel";
import { Alert, Card, DeviceIcon, Empty, formatDeviceLabel, isThis, pathLabel, Pill, shortNodeId, Tabs } from "./ui";

/** The terminal opens in its own window from the header, so it needs no tab of its own. */
const tabs = ["overview", "files", "activity", "access"] as const;
type Tab = (typeof tabs)[number];
const tabIcons = { overview: LayoutGrid, files: Folder, activity: History, access: ShieldCheck };

export function DeviceDetail() {
  const { t, devices, loading, deviceName } = useApp();
  const params = useParams();
  const { openTerminal } = useTerminalWindow(), terminalNode = useTerminalNode();
  const id = decodeURIComponent(params.id || ""), tab = (params.tab || "overview") as Tab | "desktop" | "browser";
  const device = devices.find(item => item.node_id === id);
  if (tab !== "desktop" && tab !== "browser" && !tabs.includes(tab)) return <Navigate to={"/app/device/" + encodeURIComponent(id)} replace />;
  if (!device) return loading ? null : <Empty icon={Plug} title={t("找不到这台设备", "Device not found")} actions={<Link className="cx-btn" to="/app/devices">{t("全部设备", "All devices")}</Link>}>{t("它可能已被移除，或尚未与本机配对。", "It may have been removed, or it is not paired with this device yet.")}</Empty>;
  const local = isThis(device), reachable = local || device.online;
  const labels: Record<Tab, string> = { overview: t("概览", "Overview"), files: t("文件", "Files"), activity: t("操作记录", "Activity"), access: t("权限", "Access") };
  const terminals = device.caps.terminals !== false && reachable;
  const seen = since(device.last_seen, t);
  // Seen moments ago yet not reachable: another device still talks to it, this one cannot.
  const recent = !!device.last_seen && Date.now() / 1000 - device.last_seen < 120;
  return <>
    <div className="cx-device-head">
      <span className="cx-card-icon"><DeviceIcon device={device} size={24} /></span>
      <div className="cx-grow">
        <div className="cx-device-title">
          {(() => { const info = formatDeviceLabel(device.name, device.node_id, t); return <h1>{info.label}{info.rawHidden && <span className="cx-sr"> {info.rawHidden}</span>}</h1>; })()}
          <RenameDevice device={device} />
          {local ? <Pill tone="accent">{t("本机", "This device")}</Pill> : relationOf(device) !== "peer" && <Pill tone={relationTones[relationOf(device)]}>{relationLabel(relationOf(device), t)}</Pill>}
        </div>
        <div className="cx-device-meta"><span className={"cx-dot " + (reachable ? "online" : "")} aria-hidden="true" />{local ? t("在线", "Online") : reachable ? <>{t("在线", "Online")}<span aria-hidden="true">·</span>{pathLabel(device, t, deviceName)}</> : recent ? t("这台设备连不上它", "Unreachable from this device") : <>{t("离线", "Offline")}{seen && <><span aria-hidden="true">·</span>{t("最近在线 ", "last seen ") + seen}</>}</>}</div>
      </div>
      <div className="cx-actions">
        {local && !inAndroidApp() && <button className="cx-btn" onClick={() => openExtendScreen()} title={t("把本机屏幕扩展到另一台设备作为副屏", "Extend this computer's screen onto another device")}><MonitorUp size={16} aria-hidden="true" />{t("扩展屏幕", "Extend screen")}</button>}
        {!local && tab !== "desktop" && <DesktopButton node={device.node_id} disabled={!reachable || device.caps.desktop === false} />}
        <button className="cx-btn" disabled={!terminals} onClick={() => openTerminal({ node: terminalNode(device) })}>{t("已有会话", "Existing sessions")}</button>
        <button className="cx-btn primary" disabled={!terminals} title={device.caps.terminals === false ? t("这台设备没有允许你打开终端。", "This device has not allowed you to open terminals.") : !reachable ? t("设备离线，恢复连接后即可打开终端。", "The device is offline. Open a terminal once it reconnects.") : undefined} onClick={() => openTerminal({ node: terminalNode(device), create: true })}><SquareTerminal size={16} aria-hidden="true" />{t("打开终端", "Open terminal")}</button>
      </div>
    </div>
    <Tabs label={t("设备分区", "Device sections")} items={tabs.filter(item => !local || item !== "files").map(item => ({ to: devicePath(device, item === "overview" ? "" : item), label: labels[item], icon: tabIcons[item] }))} />
    {tab === "overview" && <Overview device={device} />}
    {tab === "desktop" && <DesktopTab device={device} />}
    {tab === "files" && <Files key={device.node_id} device={device} />}
    {(tab === "activity" || tab === "browser") && <>
      <AccessLog key={device.node_id + tab} initialNode={local ? "" : device.node_id} scoped initialCapability={tab === "browser" ? "browser" : ""} />
      {!local && device.caps.browser && <BrowserTab key={device.node_id + tab} device={device} expanded={tab === "browser"} />}
    </>}
    {tab === "access" && <AccessTab device={device} />}
  </>;
}
function Overview({ device }: { device: Device }) {
  const { t } = useApp();

  const local = isThis(device), reachable = local || device.online;
  const desktopOnly = !local && reachable && relationOf(device) === "host" &&
    device.caps.desktop === true && device.caps.terminals === false && device.caps.browser === false &&
    Object.entries(device.caps).every(([key, enabled]) => key === "desktop" || !enabled);
  return <div className="cx-stack loose">
    {desktopOnly && <p className="cx-muted cx-small">{t(
      "对方只向本机共享了桌面。需要使用终端或浏览器时，请在对方设备上单独授权。",
      "This device shares only its desktop with you. Terminal and browser access must be granted separately on that device.",
    )}</p>}
    <div className="cx-grid two">
      <Card label={t("连接", "Connection")}>
        <h3>{t("连接", "Connection")}</h3>
        <dl className="cx-facts">
          <div><dt>{t("连接路径", "Path")}</dt><dd>{local ? t("本机", "This device") : !reachable ? t("离线", "Offline") : device.path === "direct" ? t("对等直连", "Direct peer connection") : device.path === "relay" ? t("经中继（端到端加密）", "Relayed (end-to-end encrypted)") : t("未知", "Unknown")}</dd></div>
          <div><dt>{t("延迟", "Latency")}</dt><dd>{local ? "—" : device.rtt_ms != null ? device.rtt_ms + " ms" : "—"}</dd></div>
          <div><dt>{t("最近在线", "Last seen")}</dt><dd>{reachable ? t("现在", "Now") : since(device.last_seen, t) || "—"}</dd></div>
        </dl>
      </Card>
      <Card label={t("系统", "System")}>
        <h3>{t("系统", "System")}</h3>
        <dl className="cx-facts">
          {device.os_version && <div><dt>{t("系统版本", "OS")}</dt><dd>{device.os_version}</dd></div>}
          {device.model && <div><dt>{t("机型", "Model")}</dt><dd>{device.model}</dd></div>}
          <div><dt>{t("关系", "Relationship")}</dt><dd>{local ? t("你正在使用的设备", "The device you are using") : relationOf(device) === "peer" ? t("你的设备", "Your device") : relationSentence(relationOf(device), device.name, t, relationOf(device) === "controlled" || relationOf(device) === "host" ? [t("这台设备", "This device")] : [])}</dd></div>
          <div><dt>{t("设备 ID", "Device ID")}</dt><dd className="cx-mono">{(() => { const s = shortNodeId(device.node_id); return <><span className="cx-id-pill">{s.display}</span>{s.full && <span className="cx-sr"> {s.full}</span>}</>; })()}</dd></div>
        </dl>
      </Card>
    </div>
    {!local && relationOf(device) === "peer" && device.same_identity === false && <OtherIdentity />}
    {!local && (device.same_identity !== false || device.caps.update === true) && <UpdatePanel node={device.node_id} />}
    {!local && <RemoveDevice device={device} />}
  </div>;
}
/** A paired device that is not part of this identity: subscriptions do not sync. Pairing
 * as one of your own devices merges identities, so there is no separate step. */
function OtherIdentity() {
  const { t } = useApp();
  return <Card label={t("不在你的身份中", "Not in your identity")} className="cx-detail-join">
    <div className="cx-card-head"><span className="cx-card-icon"><Users size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("不在你的身份中", "Not in your identity")}</h3>
      <p className="cx-muted cx-small">{t("这台设备已配对，但属于另一个身份，所以模型订阅不会同步。以「我的设备」方式配对时会自动合并：在两台设备上移除对方，然后在已有订阅的设备上生成配对二维码，用这台设备扫码或打开链接。这台设备原来的身份里不能还有其他设备。", "This device is paired but belongs to another identity, so model subscriptions do not sync. Pairing as one of your own devices merges identities: remove each device on the other, then create a pairing code on the device that has your subscriptions and open it on this one. This device's current identity must not include other devices.")}</p></div></div>
  </Card>;
}
/** Remove a device from this network. A lost or stolen device of your identity is
 * removed with the recovery code instead, which also replaces the identity key. */
function RemoveDevice({ device }: { device: Device }) {
  const { t, api, run, busy, setNotice } = useApp();
  const navigate = useNavigate();
  const [confirming, setConfirming] = useState(false);
  const remove = () => void run(async () => {
    await api.call("PUT", "/devices/" + encodeURIComponent(device.node_id), { revoke: true });
    setNotice(t("已移除 " + device.name, "Removed " + device.name));
    navigate("/app/devices");
  });
  return <Card label={t("移除设备", "Remove device")} className="cx-detail-remove">
    <div className="cx-card-head"><span className="cx-card-icon muted"><Trash2 size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("移除设备", "Remove device")}</h3>
      <p className="cx-muted cx-small">{relationOf(device) === "guest" ? t("撤销这台访客设备的全部访问，并从列表中删除。之后需要重新配对。", "Revoke every permission of this guest device and remove it from the list. It must pair again to come back.")
        : relationOf(device) !== "peer" ? t("撤销两台设备之间的全部访问，并从列表中删除。之后需要重新配对。", "Revoke all access between the two devices and remove it from the list. It must pair again to come back.")
        : t("把它移出你的身份：其他设备不再信任它，它也会停止同步。适合不再使用、重装过或重复出现的设备。", "Take it out of your identity: your other devices stop trusting it and it stops syncing. Use this for a device you no longer use, reinstalled, or that shows up twice.")}</p></div></div>
    {!confirming ? <div className="cx-actions"><button className="cx-btn danger" disabled={busy} onClick={() => setConfirming(true)}>{t("移除…", "Remove…")}</button></div>
      : <div className="cx-stack" style={{ marginTop: 8 }}>
        {relationOf(device) === "peer" && <Alert tone="warn">{t("设备丢失或被盗时，请改到「身份与安全」用恢复码移除。普通移除不会更换身份密钥，被盗设备仍持有旧密钥，可能重新加入。", "If the device was lost or stolen, remove it with your recovery code under Identity & security instead. A plain removal keeps the identity key, which a stolen device still holds and could use to rejoin.")}</Alert>}
        <div className="cx-actions">
          <button className="cx-btn" onClick={() => setConfirming(false)}>{t("取消", "Cancel")}</button>
          {relationOf(device) === "peer" && <Link className="cx-btn" to="/app/identity">{t("用恢复码移除", "Remove with recovery code")}</Link>}
          <button className="cx-btn danger" disabled={busy} onClick={remove}>{t("确认移除 ", "Remove ") + device.name}</button>
        </div>
      </div>}
  </Card>;
}
function DesktopTab({ device }: { device: Device }) {
  const { t, locale, openExternal } = useApp();
  const openDesktop = useOpenDesktop();
  const [open, setOpen] = useState(false);
  if (isThis(device)) return <Card className="cx-stack"><div className="cx-card-head"><span className="cx-card-icon"><DeviceIcon device={device} size={20} /></span><div className="cx-grow"><h3>{t("这就是你正在使用的设备", "This is the device you are using")}</h3>
    <p className="cx-muted">{t("要让其他设备查看这块屏幕，请在「能力与权限」中开启桌面共享。", "To let your other devices see this screen, turn on desktop sharing under Capabilities.")}</p></div></div>
    <div className="cx-actions"><Link className="cx-btn primary" to="/app/this">{t("管理桌面共享", "Manage desktop sharing")}</Link></div></Card>;
  const allowed = device.caps.desktop !== false;
  if (inAndroidApp() && allowed) return <DesktopViewer key={device.node_id} target={{ node: device.node_id, local: false }} language={locale} />;
  return <div className="cx-stack">
    {!allowed && <Alert tone="warn">{t("这台设备还没开启桌面共享。在那台设备上打开「设置 → 能力与权限 → 远程桌面」并开启共享（macOS 需为 Cranibox 授予「屏幕录制」与「辅助功能」权限）。", "This device does not share its desktop yet. On that device, open Settings → Capabilities → Remote desktop and enable sharing (on macOS, allow Screen Recording and Accessibility for Cranibox).")}</Alert>}
    {open ? <DesktopViewer target={{ node: device.node_id, local: false }} language={locale} openExternal={inShell() ? openExternal : undefined} onPopOut={() => { setOpen(false); void openDesktop(device.node_id); }} />
      : <Card className="cx-stack"><div className="cx-card-head"><span className="cx-card-icon"><Monitor size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("远程桌面", "Remote desktop")}</h3>
        <p className="cx-muted">{t("画面经端到端加密的对等连接传输。需要对方设备已开启桌面共享。", "The screen streams over an end-to-end encrypted peer connection. The other device must have desktop sharing turned on.")}</p></div></div>
        <div className="cx-actions"><DesktopButton node={device.node_id} variant="window" disabled={!allowed || !device.online} />
          <button className="cx-btn" disabled={!allowed || !device.online} onClick={() => setOpen(true)}>{t("在此显示", "Show here")}</button></div></Card>}
  </div>;
}
const directClient: DirectClient = command => request("/api/peers", command);
function BrowserTab({ device, expanded }: { device: Device; expanded: boolean }) {
  const { locale, t } = useApp();
  const [open, setOpen] = useState(expanded);
  return <details className="cx-access-section" open={open} onToggle={event => setOpen(event.currentTarget.open)}>
    <summary>{t("浏览器会话", "Browser sessions")}</summary>
    {open && <Card><BrowserTargetPanel client={directClient} node={device.node_id} language={locale} showCommand={false} /></Card>}
  </details>;
}
function AccessTab({ device }: { device: Device }) { return <DeviceAccess device={device} />; }
