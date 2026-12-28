import { DesktopButton } from "./DesktopButton";
import {
  ArrowRight,
  ArrowUpRight,
  ChevronRight,
  CirclePlus,
  CloudOff,
  Folder,
  LockKeyhole,
  Plus,
  PlugZap,
  RefreshCw,
  History,
  SquareTerminal,
  Unplug,
  Workflow,
} from "lucide-react";
import { useEffect, useState } from "react";
import { Link, useSearchParams } from "react-router-dom";
import { agentNames, type Agent, type Device } from "../personal/api";
import { useTerminalEnvironment } from "../terminal/TerminalEnvironment";
import { useTerminalWindow } from "../terminal/TerminalWindowContext";
import type { Catalog } from "../terminal/types";
import { devicePath, MacPermissionBanner, since } from "./Home";
import { useApp } from "./store";
import { useTerminalNode } from "./targets";
import {
  AgentIcon,
  Alert,
  DeviceIcon,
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
  "deepseek-harness": "dsh",
  gemini: "gemini", opencode: "opencode", copilot: "copilot", qwen: "qwen", kimi: "kimi", "cursor-agent": "cursor-agent",
};

// Do not turn remote text into shell input. The target can only select known launchers.
function useInventory(node: string) {
  const { api, agents } = useApp();
  const [revision, reload] = useState(0);
  const [result, setResult] = useState<{ node: string; revision: number; found?: string[] }>();
  useEffect(() => {
    if (!node) return;
    let current = true;
    api.call<{ node: string; commands: string[] }>("GET", "/agents/installed?node=" + encodeURIComponent(node))
      .then((data) => {
        if (current) setResult({ node, revision, found: data?.node === node && Array.isArray(data.commands) ? data.commands : undefined });
      })
      .catch(() => { if (current) setResult({ node, revision }); });
    return () => { current = false; };
  }, [api, node, revision]);
  const loading = !!node && (result?.node !== node || result.revision !== revision);
  const found = loading ? undefined : result?.found;
  const launch = (id: string) => id === "deepseek-harness" && !found?.includes("dsh") && found?.includes("deepseek-harness") ? "deepseek-harness" : commands[id];
  const catalog: Agent[] = agents.map((agent) => ({ ...agent,
    installed: found ? found.includes(launch(agent.id)?.split(" ")[0]) : node === "self" && agent.installed,
  }));
  for (const id of Object.keys(commands)) {
    if (!catalog.some(a => a.id === id) && found?.includes(commands[id])) {
      catalog.push({ id, installed: true, managed: false, model: null, recommended: false, launchOnly: true });
    }
  }
  return { catalog, loading, verified: !!found, launch, rescan: () => reload(v => v + 1) };
}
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
  const { t, devices, thisDevice } = useApp();
  const available = devices.filter(terminal).sort(order);
  const [node, setNode] = useState(target || thisDevice?.node_id || available[0]?.node_id || "");
  const [selection, select] = useState(agent),
    [cwd, setCwd] = useState("");
  const device = available.find((d) => d.node_id === node);
  const local = !!device && isThis(device);
  const { catalog, launch, verified, loading } = useInventory(local ? "self" : device?.node_id || "");
  const options = catalog.filter((a) => Object.hasOwn(commands, a.id) && ((!local && !verified && !loading) || a.installed));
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
              command: active ? launch(active.id) : undefined,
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
              <code>$ {launch(active.id)}</code>
              <p>
                {!local && !verified && t("远端安装状态未知。", "Remote installation is unverified. ")}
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
            <span className="cx-brand-mark" aria-hidden="true" />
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
                <DeviceIcon device={d} size={21} />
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
    <div className="cb-line cb-agent-row">
      <AgentIcon id={agent.id} />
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
      {!compact && !agent.launchOnly && (agent.installed || agent.managed) && (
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
  const { t, devices, thisDevice } = useApp();
  const [remote, select] = useState("");
  const peers = devices.filter((d) => !isThis(d) && terminal(d)).sort(order);
  const target = peers.find((d) => d.node_id === remote);
  const { catalog, loading, launch, verified, rescan } = useInventory(target?.node_id || "self");
  const installed = catalog.filter((a) => a.installed),
    rest = catalog.filter((a) => !a.installed);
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
          <button className="cx-btn" disabled={loading} onClick={rescan}>{loading ? t("检测中…", "Checking…") : t("重新检测", "Scan again")}</button>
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
          <h2>{verified ? t("已安装", "Installed") + " · " + installed.length : t("远程启动", "Remote launch")}</h2>
          {!loading && !verified && <p className="cb-note">{t("远端检测不可用，请核对目标端版本和终端权限。下列命令可手动尝试。", "Remote installation is unverified. Check the target version and terminal access, or try a command manually.")}</p>}
          {verified && !installed.length && <p className="cb-note">{t("未检测到支持的 Agent 命令。", "No supported agent commands detected.")}</p>}
          {(loading ? [] : verified ? installed : catalog)
            .filter((a) => Object.hasOwn(commands, a.id))
            .map((a) => (
              <div key={a.id} className="cb-line">
                <AgentIcon id={a.id} />
                <div className="cx-grow">
                  <b>{agentLabel(a.id)}</b>
                  <small>
                    <code>{launch(a.id)}</code>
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
    { openTerminal } = useTerminalWindow(),
    terminalNode = useTerminalNode();
  const local = isThis(d);
  return (
    <div className="cb-line">
      <Link className="cb-device-link" to={devicePath(d)}>
        <span className="cb-node-icon">
          <DeviceIcon device={d} size={20} />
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
          <Link className="cx-icon-btn" title={t("操作记录", "Activity")} aria-label={t("操作记录", "Activity")} to={devicePath(d,"activity")}>
            <History size={17} />
          </Link>
        ) : (
          <>
            {d.caps.desktop !== false && <DesktopButton node={d.node_id} variant="icon" />}
            <Link className="cx-icon-btn" title={t("文件", "Files")} aria-label={t("文件", "Files")} to={devicePath(d, "files")}>
              <Folder size={17} />
            </Link>
          </>
        )}
      </div>
    </div>
  );
}

export function Studio({ waiting }: { waiting: number }) {
  const { t, devices, setPairing } = useApp();
  const { catalog } = useInventory("self");
  const ready = devices.filter(online).sort(order),
    installed = catalog.filter((a) => a.installed);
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
