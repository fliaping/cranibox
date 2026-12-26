import {
  ArrowRight,
  ArrowUpRight,
  Bot,
  Box,
  Cable,
  ChevronRight,
  CirclePlus,
  CloudOff,
  Cpu,
  Globe,
  LockKeyhole,
  Monitor,
  Plus,
  PlugZap,
  RefreshCw,
  SlidersHorizontal,
  SquareTerminal,
  Unplug,
  Workflow,
} from "lucide-react";
import { useEffect, useId, useState } from "react";
import { Link, useNavigate, useSearchParams } from "react-router-dom";
import { agentNames, type Agent, type Device } from "../personal/api";
import { useTerminalEnvironment } from "../terminal/TerminalEnvironment";
import { useTerminalWindow } from "../terminal/TerminalWindowContext";
import type { Catalog } from "../terminal/types";
import { devicePath, MacPermissionBanner, since } from "./Home";
import { useApp } from "./store";
import { useTerminalNode } from "./targets";
import {
  Alert,
  DeviceIcon,
  deviceKind,
  Empty,
  formatDeviceLabel,
  isThis,
  Loading,
  pathLabel,
  Pill,
  Sheet,
  type Translate,
} from "./ui";
import { relationLabel, relationOf } from "./relations";

export function Brand() {
  return (
    <svg width="36" height="38" viewBox="0 0 40 42" fill="none" aria-hidden="true">
      <path d="M18 1.9q2-1.2 4 0l15 8.5-9 5.1-8-4.6-8 4.6 8 4.6 8-4.6 9 5.1-17 9.8L3 20.6v-10z" fill="#7775ff" />
      <path d="M3 10.5 20 20v20L5 31.5Q3 30.3 3 28Z" fill="#4a48e9" />
      <path d="m20 20 17-9.5v9.9l-8.5 4.9V30l8.5-4.8V29q0 1.5-2 2.7L20 40z" fill="#3738bc" />
      <path d="M3 10.5 20 20l8.5-4.8-8.5-5-8.4 4.9" fill="#adafff" />
      <path d="m11.5 15.2 8.5 4.9v9.7l-8.5-4.9z" fill="#fff" opacity=".95" />
    </svg>
  );
}

function Core() {
  const id = useId().replace(/:/g, "");
  const paint = (s: string) => "url(#" + id + s + ")";
  return (
    <svg className="cb-core" viewBox="0 0 200 182" fill="none" aria-hidden="true">
      <defs>
        {[
          ["top", "#c8f5ff", "#8484ff"],
          ["left", "#958aff", "#4538e7"],
          ["right", "#566dff", "#3230bf"],
          ["ice", "#ffffff", "#a3b8ff"],
        ].map(([key, a, b]) => (
          <linearGradient key={key} id={id + key} x2=".55" y2="1">
            <stop stopColor={a} />
            <stop offset="1" stopColor={b} />
          </linearGradient>
        ))}
        <radialGradient id={id + "glow"}>
          <stop stopColor="#4a48ed" stopOpacity=".46" />
          <stop offset="1" stopColor="#697dff" stopOpacity="0" />
        </radialGradient>
      </defs>
      <ellipse cx="100" cy="144" rx="96" ry="36" fill={paint("glow")} />
      {[10, 0].map((y) => (
        <path
          key={y}
          transform={"translate(0 " + y + ")"}
          d="M23 119 100 80l77 39-77 39z"
          fill="#7685ff"
          fillOpacity=".11"
          stroke="#95a6ff"
          strokeOpacity=".64"
        />
      ))}
      <g strokeLinejoin="round" strokeWidth="1.2">
        <path
          d="M100 14 159 45Q164 48 164 54V111Q164 117 158 120L106 149Q100 152 94 149L42 120Q36 117 36 111V54Q36 48 41 45Z"
          fill={paint("left")}
          stroke="#7269fd"
        />
        <path d="M100 82 164 49V111Q164 117 158 120L106 149Q102 151 100 150Z" fill={paint("right")} />
        <path
          d="M40 46 94 17Q100 13 106 17L160 46Q165 49 159 52L106 81Q100 85 94 81L41 52Q35 49 40 46Z"
          fill={paint("top")}
          stroke={paint("ice")}
        />
        <path d="M37 56 100 90 163 56M37 109 100 143 163 109M100 84V150" stroke="#d5deff" opacity=".55" />
        <path d="m47 49 53-28 53 28-53 29z" stroke="white" opacity=".62" />
        <g stroke="#fff" strokeWidth="3.2" strokeLinecap="round">
          <path d="M51 91v-9l12 6 9-5 13 7v12l-11 6v10m-14-13 14 7m38 3 12-7V93l15-8V73m-15 29 16-9 9 5v8" opacity=".9" />
          {[
            [51, 91],
            [72, 83],
            [60, 105],
            [74, 118],
            [112, 115],
            [139, 73],
            [149, 106],
            [124, 102],
          ].map(([x, y]) => (
            <circle key={x} cx={x} cy={y} r="3" fill="#fff" strokeWidth="1.5" />
          ))}
          <path d="m78 48 19-10 13 7 9-5m-22-2v14l14 7m-14-7-9 5" />
          {[
            [78, 48],
            [97, 38],
            [119, 40],
            [111, 59],
            [88, 57],
          ].map(([x, y]) => (
            <ellipse key={x} cx={x} cy={y} rx="4.4" ry="2.7" fill="white" stroke="none" />
          ))}
        </g>
      </g>
    </svg>
  );
}

function label(d: Device, t: Translate) {
  return formatDeviceLabel(d.name, d.node_id, t).label;
}
const online = (d: Device) => isThis(d) || d.online;
const terminal = (d: Device) => online(d) && d.caps.terminals !== false;
const order = (a: Device, b: Device) =>
  Number(isThis(b)) - Number(isThis(a)) || Number(b.online) - Number(a.online) || a.name.localeCompare(b.name);
const commands: Record<string, string> = {
  codex: "codex",
  "claude-code": "claude",
  hermes: "hermes",
  pi: "pi",
  openclaw: "openclaw tui",
  "deepseek-harness": "deepseek-harness",
};
const agentLabel = (id: string) => agentNames[id] || id;
export function startPath(agent = "", node = "") {
  return "?" + new URLSearchParams({ start: agent, target: node });
}
export function NewSession() {
  const [params, setParams] = useSearchParams();
  if (!params.has("start")) return null;
  return (
    <Launcher
      key={params.toString()}
      agent={params.get("start") || ""}
      target={params.get("target") || ""}
      close={() => {
        const next = new URLSearchParams(params);
        next.delete("start");
        next.delete("target");
        setParams(next, { replace: true });
      }}
    />
  );
}
function Launcher({ agent, target, close }: { agent: string; target: string; close: () => void }) {
  const { t, devices, thisDevice, agents } = useApp();
  const available = devices.filter(terminal).sort(order);
  const [node, setNode] = useState(target || thisDevice?.node_id || available[0]?.node_id || "");
  const [selection, select] = useState(agent),
    [cwd, setCwd] = useState("");
  const device = available.find((d) => d.node_id === node);
  const local = !!device && isThis(device);
  const options = agents.filter((a) => Object.hasOwn(commands, a.id) && (!local || a.installed));
  const active = options.find((a) => a.id === selection);
  const terminalNode = useTerminalNode(),
    { openTerminal } = useTerminalWindow();
  return (
    <Sheet title={t("新建会话", "New session")} onClose={close} t={t}>
      {!available.length ? (
        <p>
          {t(
            "没有可用的终端，请先检查设备连接和共享权限。",
            "No terminal available. Check device connections and sharing permissions.",
          )}
        </p>
      ) : (
        <form
          onSubmit={(e) => {
            e.preventDefault();
            if (!device || (selection && !active)) return;
            openTerminal({
              node: terminalNode(device),
              create: true,
              fresh: true,
              cwd: cwd.trim() || undefined,
              command: active ? commands[active.id] : undefined,
            });
            close();
          }}
        >
          <label className="cx-field">
            {t("运行设备", "Run on")}
            <select
              value={node}
              onChange={(e) => {
                setNode(e.target.value);
                setCwd("");
              }}
            >
              {!device && (
                <option disabled value={node}>
                  {t("请选择在线设备", "Choose an online device")}
                </option>
              )}
              {available.map((d) => (
                <option key={d.node_id} value={d.node_id}>
                  {label(d, t)} · {pathLabel(d, t)}
                </option>
              ))}
            </select>
          </label>
          <label className="cx-field">
            {t("会话类型", "Session type")}
            <select value={selection} onChange={(e) => select(e.target.value)}>
              <option value="">{t("终端", "Terminal")}</option>
              {selection && !active && (
                <option value={selection} disabled>
                  {t("请选择可用的 Agent", "Select an available agent")}
                </option>
              )}
              {options.map((a) => (
                <option key={a.id} value={a.id}>
                  {agentLabel(a.id)}
                </option>
              ))}
            </select>
          </label>
          <label className="cx-field">
            {t("工作目录（可选）", "Working directory (optional)")}
            <input
              value={cwd}
              onChange={(e) => setCwd(e.target.value)}
              placeholder={t("使用目标设备的默认目录", "Default directory on target")}
            />
          </label>
          {active && (
            <div className="cb-preview">
              <code>$ {commands[active.id]}</code>
              <p>
                {!local && t("远端安装状态未知。", "Remote installation is unverified. ")}
                {t("启动命令会填入新终端，按回车执行。", "Press Enter in the new terminal to run the prepared command.")}
              </p>
            </div>
          )}
          <div className="cx-actions cb-end">
            <button type="button" className="cx-btn" onClick={close}>
              {t("取消", "Cancel")}
            </button>
            <button className="cx-btn primary" disabled={!device || (!!selection && !active)}>
              {t("打开会话", "Open session")}
              <ArrowRight size={15} />
            </button>
          </div>
        </form>
      )}
    </Sheet>
  );
}
function NewLink({ target }: { target?: string }) {
  const { t } = useApp();
  return (
    <Link className="cx-btn primary" to={startPath("", target)}>
      <Plus size={16} />
      {t("新建会话", "New session")}
    </Link>
  );
}

function Mesh() {
  const { t, devices, thisDevice, setPairing, deviceName } = useApp();
  const peers = devices.filter((d) => !isThis(d)).sort(order);
  const shown = peers.slice(0, 4);
  const total = shown.length;
  const positions = shown.map((_, i) => ({
    x: i % 2 ? 79 : 21,
    y: total <= 2 || (total === 3 && i === 1) ? 50 : i < 2 ? 29 : 71,
  }));
  return (
    <section className="cb-map" aria-label={t("互联概览", "Connection overview")}>
      <div className="cb-map-top">
        <span>
          <Workflow size={16} />
          {t("设备网络", "Device network")}
        </span>
        {total > 0 && (
          <Link to="/app/devices?view=map">
            {t("完整拓扑", "Full map")}
            <ArrowUpRight size={14} />
          </Link>
        )}
      </div>
      <div className="cb-stage">
        <svg className="cb-wires" viewBox="0 0 1000 240" preserveAspectRatio="none" aria-hidden="true">
          {positions.map(({ x, y }, i) => {
            const dx = x < 50 ? -1 : 1;
            const line =
              "M 500 116 C " + (500 + dx * 155) + " 116, " + (500 + dx * 105) + " " + y * 2.4 + ", " + x * 10 + " " + y * 2.4;
            return (
              <g className={shown[i].online ? "live" : "idle"} key={i}>
                <path d={line} />
                {shown[i].online && <path className="cb-wave" d={line} />}
              </g>
            );
          })}
        </svg>
        {thisDevice && (
          <Link className="cb-core-link" to={devicePath(thisDevice)}>
            <Core />
            <b>{label(thisDevice, t)}</b>
            <small>
              <i className="cb-dot on" />
              {t("本机", "This device")}
            </small>
          </Link>
        )}
        {shown.map((d, i) => {
          return (
            <Link
              key={d.node_id}
              to={devicePath(d)}
              title={label(d, t)}
              className={"cb-node " + (d.online ? "live" : "idle")}
              style={{ left: positions[i].x + "%", top: positions[i].y + "%" }}
            >
              <span className="cb-node-icon">
                <DeviceIcon kind={deviceKind(d)} size={21} />
                <i className={"cb-dot " + (d.online ? "on" : "")} />
              </span>
              <span className="cx-grow">
                <b>{label(d, t)}</b>
                <small>{pathLabel(d, t, deviceName)}</small>
              </span>
            </Link>
          );
        })}
        {total < 2 && (
          <button className={"cb-node cb-pair" + (!total ? " first" : "")} onClick={() => setPairing(true)}>
            <Plus size={17} />
            {t("配对另一台设备", "Pair another device")}
          </button>
        )}
      </div>
      <div className="cb-map-bottom">
        <span>
          <LockKeyhole size={13} />
          {t("端到端加密", "End-to-end encrypted")}
        </span>
        <Link to="/app/devices">
          {peers.length > 4
            ? t("另有 " + (peers.length - 4) + " 台设备", "+" + (peers.length - 4) + " more devices")
            : t("全部设备", "All devices")}
          <ChevronRight size={14} />
        </Link>
      </div>
    </section>
  );
}

function AgentTile({ agent }: { agent: Agent }) {
  const Icon =
    (
      { codex: Box, "claude-code": Cpu, openclaw: Workflow, hermes: Cable, pi: Bot, "deepseek-harness": Globe } as Record<
        string,
        typeof Box
      >
    )[agent.id] || Bot;
  return (
    <span className={"cb-agent-icon cb-" + agent.id}>
      <Icon size={21} />
    </span>
  );
}
function AgentRow({ agent, compact = false }: { agent: Agent; compact?: boolean }) {
  const { t, api, refresh } = useApp();
  const [confirm, setConfirm] = useState(false),
    [busy, setBusy] = useState(false),
    [error, setError] = useState("");
  const name = agentLabel(agent.id);
  async function save() {
    setBusy(true);
    setError("");
    try {
      await api.call("PUT", "/agents/" + encodeURIComponent(agent.id), { managed: !agent.managed, model: agent.model });
      await refresh();
      setConfirm(false);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }
  return (
    <div className="cb-line">
      <AgentTile agent={agent} />
      <div className="cx-grow">
        <b>{name}</b>
        <small>
          {!agent.installed
            ? t("本机未检测到", "Not detected locally")
            : agent.managed
              ? t("已配置 MCP", "MCP configured")
              : t("本机已安装", "Installed locally")}
        </small>
      </div>
      {!compact && (agent.installed || agent.managed) && (
        <button className="cx-btn small" onClick={() => setConfirm(true)}>
          {agent.managed ? t("断开接入", "Disconnect") : t("接入 MCP", "Connect MCP")}
        </button>
      )}
      {agent.installed && Object.hasOwn(commands, agent.id) && (
        <Link className="cx-btn small" to={startPath(agent.id)}>
          {t("新建会话", "New session")}
          <ArrowUpRight size={14} />
        </Link>
      )}
      {confirm && (
        <Sheet
          title={name + " · MCP"}
          t={t}
          onClose={() => {
            if (!busy) setConfirm(false);
          }}
        >
          <p>
            {agent.managed
              ? t(
                  "移除 CraniBox 管理的配置并恢复原设置。已有会话需重新打开才能应用变更。",
                  "Remove the configuration managed by CraniBox and restore prior settings. Reopen existing sessions to apply the change.",
                )
              : t(
                  "为本机 Agent 写入 MCP 工具和审批配置。重新打开 Agent 后，它就能按已有访问权限使用配对设备和操控工具。",
                  "Configure MCP tools and approval hooks for this local agent. Reopen it to use paired devices and control tools under existing access rules.",
                )}
          </p>
          {error && <Alert>{error}</Alert>}
          <div className="cx-actions cb-end">
            <button className="cx-btn" disabled={busy} onClick={() => setConfirm(false)}>
              {t("取消", "Cancel")}
            </button>
            <button className="cx-btn primary" disabled={busy} onClick={() => void save()}>
              {agent.managed ? t("确认断开", "Disconnect") : t("确认接入", "Connect")}
            </button>
          </div>
        </Sheet>
      )}
    </div>
  );
}
export function Agents() {
  const { t, agents, devices, thisDevice } = useApp();
  const [remote, select] = useState("");
  const peers = devices.filter((d) => !isThis(d) && terminal(d)).sort(order);
  const target = peers.find((d) => d.node_id === remote);
  const installed = agents.filter((a) => a.installed),
    rest = agents.filter((a) => !a.installed);
  return (
    <>
      <div className="cx-page-head">
        <div>
          <h1>{t("Agent 中心", "Agents")}</h1>
          <p>{t("在本机接入工具，或选择一台设备启动 Agent。", "Connect local tools or start an agent on a paired device.")}</p>
        </div>
        <div className="cx-actions">
          {!target && (
            <Link className="cx-btn" to="/app/agent-access">
              <PlugZap size={16} />
              {t("手动配置 MCP", "Manual MCP setup")}
            </Link>
          )}
          <NewLink target={target?.node_id} />
        </div>
      </div>
      {!!peers.length && (
        <div className="cb-filters">
          <button className="cx-btn small" aria-pressed={!target} onClick={() => select("")}>
            {thisDevice && label(thisDevice, t) + " · "}
            {t("本机", "Local")}
          </button>
          {peers.map((d) => (
            <button key={d.node_id} className="cx-btn small" aria-pressed={target === d} onClick={() => select(d.node_id)}>
              {label(d, t)}
            </button>
          ))}
        </div>
      )}
      {target ? (
        <div className="cb-panel">
          <h2>{t("远程启动", "Remote launch")}</h2>
          <p className="cb-note">
            {t(
              "无法检测远端安装状态。请选择该设备上已有的 Agent，在终端确认启动。",
              "Remote installation is unverified. Choose an agent already installed on this device and confirm in the terminal.",
            )}
          </p>
          {agents
            .filter((a) => Object.hasOwn(commands, a.id))
            .map((a) => (
              <div key={a.id} className="cb-line">
                <AgentTile agent={a} />
                <div className="cx-grow">
                  <b>{agentLabel(a.id)}</b>
                  <small>
                    <code>{commands[a.id]}</code>
                  </small>
                </div>
                <Link className="cx-btn small" to={startPath(a.id, target.node_id)}>
                  {t("新建会话", "New session")}
                  <ArrowUpRight size={14} />
                </Link>
              </div>
            ))}
        </div>
      ) : (
        <>
          <div className="cb-panel">
            <h2>
              {t("已安装", "Installed")} <small>{installed.length}</small>
            </h2>
            {installed.map((a) => (
              <AgentRow key={a.id} agent={a} />
            ))}
            {!installed.length && (
              <p className="cb-note">
                {t(
                  "暂未检测到本机 Agent。安装后刷新，或从新建会话选择其他设备。",
                  "No agents detected locally. Refresh after installation or start a session on another device.",
                )}
              </p>
            )}
          </div>
          {rest.length > 0 && (
            <div className="cb-panel">
              <h2>{t("支持的其他 Agent", "Other supported agents")}</h2>
              {rest.map((a) => (
                <AgentRow key={a.id} agent={a} />
              ))}
            </div>
          )}
        </>
      )}
    </>
  );
}

function QuickDevice({ d }: { d: Device }) {
  const { t, deviceName } = useApp(),
    navigate = useNavigate(),
    { openTerminal } = useTerminalWindow(),
    terminalNode = useTerminalNode();
  const local = isThis(d);
  return (
    <div className="cb-line">
      <Link className="cb-device-link" to={devicePath(d)}>
        <span className="cb-node-icon">
          <DeviceIcon kind={deviceKind(d)} size={20} />
        </span>
        <span className="cx-grow">
          <b>{label(d, t)}</b>
          <small>
            {relationOf(d) !== "peer" && !local && relationLabel(relationOf(d), t) + " · "}
            {pathLabel(d, t, deviceName)}
          </small>
        </span>
      </Link>
      <div className="cb-mini">
        {terminal(d) && (
          <button
            title={t("终端", "Terminal")}
            aria-label={t("终端", "Terminal")}
            className="cx-icon-btn"
            onClick={() => openTerminal({ node: terminalNode(d), create: true })}
          >
            <SquareTerminal size={17} />
          </button>
        )}
        {local ? (
          <Link
            className="cx-icon-btn"
            title={t("共享与权限", "Sharing & permissions")}
            aria-label={t("共享与权限", "Sharing & permissions")}
            to="/app/this"
          >
            <SlidersHorizontal size={17} />
          </Link>
        ) : (
          <>
            {d.caps.desktop !== false && (
              <button
                title={t("远程桌面", "Remote desktop")}
                aria-label={t("远程桌面", "Remote desktop")}
                className="cx-icon-btn"
                onClick={() => navigate(devicePath(d, "desktop"), { state: { connect: true } })}
              >
                <Monitor size={17} />
              </button>
            )}
            {d.caps.browser !== false && (
              <Link
                className="cx-icon-btn"
                title={t("浏览器", "Browser")}
                aria-label={t("浏览器", "Browser")}
                to={devicePath(d, "browser")}
              >
                <Globe size={17} />
              </Link>
            )}
          </>
        )}
      </div>
    </div>
  );
}

export function Studio({ waiting }: { waiting: number }) {
  const { t, devices, agents, setPairing } = useApp();
  const ready = devices.filter(online).sort(order),
    installed = agents.filter((a) => a.installed);
  return (
    <div className="cb-studio">
      <div className="cx-page-head">
        <div>
          <h1>{t("互联空间", "My network")}</h1>
          <p className="cb-summary">
            <i className="cb-dot on" />
            {t(ready.length + " / " + devices.length + " 台设备在线", ready.length + " of " + devices.length + " devices online")}
            <span>·</span>
            {t(installed.length + " 个本机 Agent", installed.length + " local " + (installed.length === 1 ? "agent" : "agents"))}
          </p>
        </div>
        <div className="cx-actions">
          <button className="cx-btn" onClick={() => setPairing(true)}>
            <Plus size={16} />
            {t("添加设备", "Add device")}
          </button>
          <NewLink />
        </div>
      </div>
      <MacPermissionBanner />
      {waiting > 0 && (
        <Link className="cx-approval-strip" to="/app/inbox">
          <span className="cx-grow">{t("有 " + waiting + " 项请求等待确认", waiting + " requests awaiting review")}</span>
          {t("查看待办", "Review inbox")}
          <ChevronRight size={16} />
        </Link>
      )}
      <Mesh />
      <div className="cb-columns">
        <section className="cb-panel">
          <h2>
            {t("快速连接", "Quick connect")}
            <Link to="/app/devices">
              {t("管理设备", "Devices")}
              <ChevronRight size={14} />
            </Link>
          </h2>
          {ready.slice(0, 5).map((d) => (
            <QuickDevice key={d.node_id} d={d} />
          ))}
          {!ready.length && (
            <button className="cb-add" onClick={() => setPairing(true)}>
              <CirclePlus size={16} />
              {t("添加设备", "Add device")}
            </button>
          )}
        </section>
        <section className="cb-panel">
          <h2>
            {t("本机 Agent", "Local agents")}
            <Link to="/app/agents">
              {t("管理", "Manage")}
              <ChevronRight size={14} />
            </Link>
          </h2>
          {installed.slice(0, 5).map((a) => (
            <AgentRow compact key={a.id} agent={a} />
          ))}
          {!installed.length && <p className="cb-note">{t("尚未检测到本机 Agent", "No agents detected locally")}</p>}
          <Link className="cb-add" to="/app/agents">
            <CirclePlus size={16} />
            {t("接入 Agent", "Connect an agent")}
          </Link>
        </section>
      </div>
    </div>
  );
}

export function Sessions() {
  const { t, devices, thisDevice } = useApp(),
    { manage } = useTerminalEnvironment(),
    terminalNode = useTerminalNode(),
    { openTerminal } = useTerminalWindow();
  const [selected, setSelected] = useState(thisDevice?.node_id || ""),
    [revision, reload] = useState(0);
  const [catalog, setCatalog] = useState<Catalog>(),
    [error, setError] = useState("");
  const targets = devices.filter(terminal).sort(order),
    device = targets.find((d) => d.node_id === selected);
  const node = device ? terminalNode(device) : undefined;
  useEffect(() => {
    let active = true;
    setCatalog(undefined);
    setError("");
    if (node !== undefined)
      void manage(node, { operation: "list" }).then(
        (value: Catalog) => {
          if (active) setCatalog(value);
        },
        (e) => {
          if (active) setError(e instanceof Error ? e.message : String(e));
        },
      );
    return () => {
      active = false;
    };
  }, [node, manage, revision]);
  useEffect(() => {
    const onFocus = () => reload((x) => x + 1);
    window.addEventListener("focus", onFocus);
    return () => window.removeEventListener("focus", onFocus);
  }, []);
  const list = catalog?.sessions
    .slice()
    .sort((a, b) => (b.last_attached_at || b.created_at) - (a.last_attached_at || a.created_at));
  return (
    <>
      <div className="cx-page-head">
        <div>
          <h1>{t("会话", "Sessions")}</h1>
          <p>{t("选择设备，接着上次的终端或 Agent 会话工作。", "Choose a device to resume a terminal or agent session.")}</p>
        </div>
        <Link className="cx-btn primary" to={startPath("", device?.node_id)}>
          <Plus size={16} />
          {t("新建会话", "New session")}
        </Link>
      </div>
      <div className="cb-filters">
        {targets.map((d) => (
          <button
            className="cx-btn small"
            aria-pressed={selected === d.node_id}
            key={d.node_id}
            onClick={() => setSelected(d.node_id)}
          >
            {label(d, t)}
            {isThis(d) && t(" · 本机", " · Local")}
          </button>
        ))}
        <button className="cx-icon-btn" aria-label={t("刷新会话", "Refresh sessions")} onClick={() => reload((x) => x + 1)}>
          <RefreshCw size={16} />
        </button>
      </div>
      {!device ? (
        <Empty icon={CloudOff} title={t("请选一台可用设备", "Select an available device")} />
      ) : error ? (
        <Alert>{error}</Alert>
      ) : !catalog ? (
        <Loading label={t("正在读取会话…", "Loading sessions…")} />
      ) : !catalog.installed ? (
        <Empty icon={Unplug} title={t("此设备的终端服务不可用", "Terminals unavailable")} />
      ) : !list?.length ? (
        <Empty
          icon={SquareTerminal}
          title={t("这台设备还没有会话", "No sessions on this device")}
          actions={
            <Link className="cx-btn" to={startPath("", device.node_id)}>
              {t("新建会话", "New session")}
            </Link>
          }
        />
      ) : (
        <div className="cb-panel">
          {list.map((s) => (
            <div key={s.id} className="cb-line">
              <SquareTerminal size={19} />
              <div className="cx-grow">
                <b>{s.name}</b>
                <small>
                  {s.cwd} · {since(s.last_attached_at || s.created_at, t)}
                </small>
              </div>
              {s.status === "running" ? (
                <button className="cx-btn small" onClick={() => openTerminal({ node, session: s.id })}>
                  {t("继续", "Resume")}
                  <ArrowRight size={14} />
                </button>
              ) : (
                <Pill>{s.status === "ended" ? t("已结束", "Ended") : t("状态未知", "Unknown")}</Pill>
              )}
            </div>
          ))}
        </div>
      )}
    </>
  );
}
