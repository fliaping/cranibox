import { DesktopButton } from "./DesktopButton";
import { openExtendScreen } from "./ExtendScreen";
import { TransferLink } from "./Files";
import { dropped, exchange, reason, send, type Rights } from "./transfers";
import { inAndroidApp } from "./shell";
import { QrCode, Folder, List, MonitorUp, Workflow, Search, Bell, ChevronRight, ExternalLink, Lock, Plus, ShieldAlert, SquareTerminal } from "lucide-react";
import { useCallback, useState } from "react";
import { Link, useNavigate, useSearchParams } from "react-router-dom";
import type { Capabilities, Capability, Device, Relation } from "../personal/api";
import { macProvider, pendingPermission, RestartAppButton, usePermissionRefresh } from "./Capabilities";
import { DeviceGraph } from "./DeviceGraph";
import { RenameDevice } from "./RenameDevice";
import { relationLabel, relationOf, relationTones } from "./relations";
import { useTerminalWindow } from "../terminal/TerminalWindowContext";
import { useApp } from "./store";
import { approvalTitle, DeviceIcon, formatDeviceLabel, isThis, pathLabel, Pill, type Translate } from "./ui";
import { useTerminalNode } from "./targets";

export const deviceCaps = ["terminals", "desktop", "computer", "browser"] as const;
export function devicePath(device: Device, tab = "") {
  return "/app/device/" + encodeURIComponent(device.node_id) + (tab ? "/" + tab : "");
}
export function since(seconds: number | null | undefined, t: Translate) {
  if (!seconds) return "";
  const age = Math.max(0, Math.round(Date.now() / 1000 - seconds));
  if (age < 60) return t("刚刚", "just now");
  if (age < 3600) return t(Math.round(age / 60) + " 分钟前", Math.round(age / 60) + " min ago");
  if (age < 86400) return t(Math.round(age / 3600) + " 小时前", Math.round(age / 3600) + " h ago");
  return new Date(seconds * 1000).toLocaleDateString();
}

/** Proactive macOS permission alert on the home screen so missing Screen Recording / Accessibility is immediately actionable. */
export function MacPermissionBanner() {
  const { t, api } = useApp();
  const [desktop, setDesktop] = useState<Capability | null>(null);
  const [busy, setBusy] = useState(false);

  const read = useCallback(async () => {
    try { setDesktop(macProvider(await api.call<Capabilities>("GET", "/capabilities")) ?? null); }
    catch { setDesktop(null); }
  }, [api]);
  const load = usePermissionRefresh(read, !!desktop?.permissions.some(pendingPermission));
  const restart = desktop?.permissions.some(p => p.state === "restart_required");
  const missingScreen = desktop?.permissions.some(p => p.id === "screen_recording" && p.state === "denied") ?? false;
  const missingAccess = desktop?.permissions.some(p => p.id === "accessibility" && p.state === "denied") ?? false;
  if (!desktop || !(missingScreen || missingAccess || restart)) return null;

  async function grant(permission: string) {
    if (!desktop) return;
    setBusy(true);
    try {
      const action = desktop.actions.includes("request_permissions") ? "request_permissions" : "open_settings";
      await api.call("POST", "/capabilities/" + encodeURIComponent(desktop.id) + "/" + action, { permission });
    } catch { /* Handled on capabilities page. */ }
    finally { setBusy(false); void load(); }
  }

  const title = missingScreen && missingAccess
    ? t("远程查看和控制需要屏幕录制与辅助功能权限", "Remote viewing and control need Screen Recording and Accessibility")
    : missingScreen ? t("远程查看需要屏幕录制权限", "Remote viewing needs Screen Recording")
    : missingAccess ? t("远程控制需要辅助功能权限", "Remote control needs Accessibility")
    : t("系统已授权", "Permission granted");
  const hint = restart
    ? t("重启 Cranibox 即可应用新授权。", "Restart Cranibox to apply the new permission.")
    : t("在系统设置中打开对应开关，授权后此提示会自动更新。", "Enable access in System Settings. This notice updates automatically.");

  return <section className="cx-perm-banner" role="alert" aria-label={title}>
    <ShieldAlert size={20} aria-hidden="true" />
    <div className="cx-grow">
      <strong>{title}</strong>
      <small>{hint}</small>
    </div>
    <div className="cx-actions">
      {missingScreen && <button className="cx-btn small primary" disabled={busy} onClick={() => void grant("screen_recording")}>
        <ExternalLink size={13} aria-hidden="true" />{t("开启屏幕录制", "Enable Screen Recording")}
      </button>}
      {missingAccess && <button className={"cx-btn small" + (!missingScreen ? " primary" : "")} disabled={busy} onClick={() => void grant("accessibility")}>
        <ExternalLink size={13} aria-hidden="true" />{t("开启辅助功能", "Enable Accessibility")}
      </button>}
      {restart && <RestartAppButton disabled={busy} />}
      <Link className="cx-btn small" to="/app/this">{t("权限向导", "Permissions")}</Link>
    </div>
  </section>;
}

/** One device per row: what it is, how it is reached, and the three things people open on it. */
function DeviceRow({ device }: { device: Device }) {
  const { t, deviceName, api, setNotice } = useApp();
  const [drag, setDrag] = useState(false);
  const navigate = useNavigate(), { openTerminal } = useTerminalWindow(), terminalNode = useTerminalNode();
  const local = isThis(device), reachable = local || device.online, relation = relationOf(device);
  const info = formatDeviceLabel(device.name, device.node_id, t);
  // Only what this device lets you open: a row of greyed-out buttons says nothing useful.
  const terminals = device.caps.terminals !== false, desktop = device.caps.desktop !== false;
  const seen = since(device.last_seen, t);
  // Seen moments ago yet not reachable: another device still talks to it, this one cannot.
  const recent = !!device.last_seen && Date.now() / 1000 - device.last_seen < 120;
  const receive = async (data: DataTransfer) => {
    try {
      const files = await dropped(data);
      const { rights } = await exchange<{ rights: Rights }>(api, device.node_id, "info");
      if (!rights.receive && !rights.write) throw Error(t("对方未开启文件接收。", "Receiving files is disabled on that device."));
      if (!files.length) throw Error(t("未找到文件。", "No files found."));
      send(api, device.node_id, files, rights.receive ? "Inbox" : "");
      navigate("/app/transfers");
    } catch (error) { setNotice(reason(error)); }
  };
  return <section data-drop={drag} onDragOver={e=>{ if(e.dataTransfer.types.includes("Files")){e.preventDefault();setDrag(!local && reachable);} }}
    onDragLeave={e=>{if(!e.currentTarget.contains(e.relatedTarget as Node|null))setDrag(false);}}
    onDrop={e=>{e.preventDefault();setDrag(false);if(!local && reachable)void receive(e.dataTransfer);}}
    className={"cx-device " + (reachable ? "" : "offline")} aria-label={device.name}>
    <span className="cx-card-icon"><DeviceIcon device={device} size={20} /></span>
    <div className="cx-grow">
      <div className="cx-device-title">
        <Link className="cx-device-name" to={devicePath(device)}><h3>{info.label}{info.rawHidden && <span className="cx-sr"> {info.rawHidden}</span>}</h3></Link>
        <RenameDevice device={device} />
        {info.shortId && <span className="cx-id-pill">{info.shortId}</span>}
        {local ? <Pill tone="accent">{t("本机", "This device")}</Pill> : relation !== "peer" ? <Pill tone={relationTones[relation]}>{relationLabel(relation, t)}</Pill> : null}
      </div>
      <div className="cx-device-meta"><span className={"cx-dot " + (reachable ? "online" : "")} aria-hidden="true" />
        {local ? t("在线", "Online") : reachable ? <>{t("在线", "Online")}<span aria-hidden="true">·</span>{pathLabel(device, t, deviceName)}</> : recent ? t("这台设备连不上它", "Unreachable from this device") : <>{t("离线", "Offline")}{seen && <><span aria-hidden="true">·</span>{t("最近在线 ", "last seen ") + seen}</>}</>}
      </div>
    </div>
    {reachable && <div className="cx-quick">
      {local && !inAndroidApp() && <button className="cx-btn small" onClick={() => openExtendScreen()} title={t("把本机屏幕扩展到另一台设备作为副屏", "Extend this computer's screen onto another device")}><MonitorUp size={15} aria-hidden="true" />{t("扩展屏幕", "Extend screen")}</button>}
      {terminals && <button className="cx-btn small" onClick={() => openTerminal({ node: terminalNode(device), create: true })}><SquareTerminal size={15} aria-hidden="true" />{t("终端", "Terminal")}</button>}
      {terminals && <button className="cx-btn small" onClick={() => openTerminal({ node: terminalNode(device) })}>{t("会话", "Sessions")}</button>}
      {!local && <>
        {desktop && <DesktopButton node={device.node_id} variant="small" />}
        <Link className="cx-btn small" to={devicePath(device,"files")}><Folder size={15}/>{t("文件","Files")}</Link>
      </>}
    </div>}
    <Link className="cx-icon-btn cx-device-open" to={devicePath(device)} aria-label={t("查看 " + info.label, "Open " + info.label)}><ChevronRight size={18} aria-hidden="true" /></Link>
  </section>;
}
/** The home of the app: every device, how it is connected, and one click into each. */
export function Devices() {
  const { t, devices, approvals, setPairing, deviceName } = useApp();
  const [params,setParams]=useSearchParams();
  const map=params.get("view")==="map" && devices.length>1;
  const [query,setQuery]=useState(""),[onlyOnline,setOnline]=useState(false);
  const order = (a: Device, b: Device) => Number(isThis(b)) - Number(isThis(a)) || Number(b.online) - Number(a.online) || a.name.localeCompare(b.name);
  const of = (relation: Relation) => devices.filter(device => (isThis(device) ? "peer" : relationOf(device)) === relation
    && (!onlyOnline || isThis(device) || device.online)
    && [device.name,device.os_version,device.node_id,device.model].join(" ").toLowerCase().includes(query.trim().toLowerCase())).sort(order);
  // Who may use whom decides the group: a device you control is not one that controls you.
  const groups = ([
    ["peer", t("我的设备", "My devices"), t("同一身份，可以互相使用", "one identity, each can use the other")],
    ["controlled", t("受控设备", "Controlled devices"), t("你可以在上面执行任务，它们不能访问你的设备", "you can run tasks on them; they cannot reach yours")],
    ["host", t("共享给我的设备", "Shared with me"), t("别人允许你使用，它们不能访问你的设备", "others let you use them; they cannot reach yours")],
    ["guest", t("访客设备", "Guest devices"), t("只能使用你逐项允许的功能", "can use only what you allow")],
    ["controller", t("控制这台设备的设备", "Devices that control this one"), t("可以在这台设备上执行任务，这台设备不能访问它们", "they can run tasks here; this device cannot reach them")],
  ] as [Relation, string, string][]).map(([relation, title, note]) => ({ relation, title, note, list: of(relation) })).filter(group => group.list.length);
  const others = devices.filter(device => !isThis(device)), online = others.filter(device => device.online);
  const relayed = online.filter(device => device.path === "relay").length, offline = others.length - online.length;
  const first = approvals[0];
  return <>
    <div className="cx-page-head"><div><h1>{t("设备", "Devices")}</h1>
      <p className="cx-summary">
        <span><Lock size={13} aria-hidden="true" />{t("端到端加密", "End-to-end encrypted")}</span>
        {others.length > 0 && <span>{t(online.length + " / " + others.length + " 台其他设备在线", online.length + " of " + others.length + " other devices online")}</span>}
        {online.length - relayed > 0 && <span>{t(online.length - relayed + " 台直连", online.length - relayed + " direct")}</span>}
        {relayed > 0 && <span className="warn">{t(relayed + " 台经中继", relayed + " relayed")}</span>}
        {offline > 0 && <span>{t(offline + " 台离线", offline + " offline")}</span>}
      </p></div>
      <div className="cx-actions"><TransferLink/>
        {inAndroidApp() ? <>
          <a href="/__cranibox/android/scan" className="cx-btn primary"><QrCode size={16} />{t("扫码加入", "Scan to join")}</a>
          <button className="cx-btn" onClick={() => setPairing(true)}><Plus size={16} aria-hidden="true" />{t("更多配对方式", "More options")}</button>
        </> : <button className="cx-btn primary" onClick={() => setPairing(true)}><Plus size={16} aria-hidden="true" />{t("添加设备", "Add device")}</button>}
      </div></div>
    <MacPermissionBanner />
    {first && <Link className="cx-approval-strip" to="/app/inbox">
      <Bell size={18} aria-hidden="true" />
      <span className="cx-grow"><strong>{t(approvals.length + " 件事等你确认", approvals.length + (approvals.length === 1 ? " request needs" : " requests need") + " your decision")}</strong>
        <span className="cx-muted">{approvalTitle(first, t)} · {first.from_node ? deviceName(first.from_node) : first.agent || deviceName(first.on_node)}{approvals.length > 1 && t(" 等", " and more")}</span></span>
      <span className="cx-strip-go">{t("去处理", "Review")}<ChevronRight size={16} aria-hidden="true" /></span>
    </Link>}
    <div className="cb-filters">
      {!map && <><label className="cb-search"><Search size={16}/><input type="search" aria-label={t("搜索设备","Search devices")} placeholder={t("按名称、系统或 ID 搜索","Find by name, OS or ID")} value={query} onChange={e=>setQuery(e.target.value)}/></label>
      <button className="cx-btn small" aria-pressed={onlyOnline} onClick={()=>setOnline(!onlyOnline)}>{t("仅在线","Online only")}</button></>}
      {devices.length>1 && <div className="cb-switch"><button aria-pressed={!map} onClick={()=>setParams({})}><List size={15}/>{t("列表","List")}</button><button aria-pressed={map} onClick={()=>setParams({view:"map"})}><Workflow size={15}/>{t("拓扑","Map")}</button></div>}
    </div>
    {map ? <DeviceGraph/> : !groups.length ? <p className="cb-note">{t("没有匹配的设备","No matching devices")}</p> : groups.map(group => <div key={group.relation}>
      {groups.length > 1 && <div className="cx-list-title"><h2>{group.title}</h2><small>{group.note}</small></div>}
      <div className="cx-device-list">{group.list.map(device => <DeviceRow key={device.node_id} device={device} />)}</div>
    </div>)}
    {!others.length && (inAndroidApp()
      ? <a className="cx-add-device" href="/__cranibox/android/scan"><QrCode size={22} aria-hidden="true" /><span>{t("扫描二维码加入网络", "Scan QR code to join network")}</span>
        <small className="cx-muted">{t("在电脑上打开 Cranibox 点「添加设备」生成二维码，用手机直接扫码即可配对。", "Open Cranibox on your computer, click Add device to show a QR code, and scan it here.")}</small></a>
      : <button className="cx-add-device" onClick={() => setPairing(true)}><Plus size={22} aria-hidden="true" /><span>{t("添加第二台设备", "Add a second device")}</span>
        <small className="cx-muted">{t("在另一台电脑、服务器或手机上安装 Cranibox，然后扫码或粘贴配对链接。", "Install Cranibox on another computer, server or phone, then scan the code or paste the pairing link.")}</small></button>)}

  </>;
}
