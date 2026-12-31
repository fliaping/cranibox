import { Download } from "lucide-react";
import { useCallback, useEffect, useRef, useState, useSyncExternalStore } from "react";
import { RemoteApprovalDialog, useRemote } from "../access/Remote";
import { accessWaits, subscribeAccessWaits } from "../access/request";
import type { NodeUpdate, UpdateAccepted, UpdateAdopted, UpdateChannel, UpdatePhase, UpdateRequest, UpdateSource, UpdateStatus } from "../types";
import { isConnectionLoss } from "../personal/api";
import { inShell, shellCall } from "./shell";
import { store, stored, useApp } from "./store";
import { Alert, Card, Pill, Sheet } from "./ui";

const channels: UpdateChannel[] = ["latest", "dev", "next"];
const sources: UpdateSource[] = ["auto", "npm", "npmmirror", "github"];

function preference<T extends string>(key: string, choices: T[]) {
  const saved = stored(key, "");
  return choices.find(choice => choice === saved) ?? choices[0];
}
/** An owner's rollback; an automatic recovery from an unhealthy version has another spec. */
const reverted = (status: UpdateStatus | null) => status?.phase === "rolled_back" && status.spec === "rollback";
const failed = (status: UpdateStatus | null) => status?.phase === "failed" || (status?.phase === "rolled_back" && !reverted(status));
/** Set while a new version runs but is not yet confirmed healthy; not a blocker to report. */
const inProgress = (reason: string) => reason.includes("already in progress");
const confirmed = (data: NodeUpdate, target: string | null) => !!target && data.version === target && data.runtime.version === target && data.runtime.state === "confirmed";
/** A failed or rolled-back record stops being shown once the device runs another
 *  confirmed version (for example after a manual installation) or a day has passed. */
const stale = (data: NodeUpdate, status: UpdateStatus | null) => {
  if (!status || !(status.phase === "failed" || status.phase === "rolled_back")) return false;
  const version = data.runtime.version;
  const moved = data.runtime.state === "confirmed" && !!version && version !== status.from && version !== status.to;
  const old = !!status.updated_at && Date.now() / 1000 - status.updated_at > 24 * 3600;
  return moved || old;
};
const message = (problem: unknown) => problem instanceof Error ? problem.message : String(problem);
type Watch = { id: string; target: string | null; phase: UpdatePhase; started: number; full: boolean };
const isLauncherReason = (reason: string) => /not started by the cranibox launcher|cranibox update launch/i.test(reason);
function renderUpdateReason(reason: string, t: (zh: string, en: string) => string) {
  if (reason.startsWith("Active remote sessions")) return t("有远程会话正在使用这台设备。请结束桌面、终端、命令或电脑操作后重新检查。", "Remote sessions are active. End desktop, terminal, command or computer sessions and check again.");
  if (isLauncherReason(reason)) {
    return <>
      <span>{t("当前进程未通过启动器运行，暂不支持自动就地重启更新。", "Started outside the Cranibox launcher — automatic in-place restart is unavailable.")}</span>
      <details className="cx-inline-details" style={{ marginTop: 4 }}>
        <summary>{t("如何通过启动器运行", "How to start with the launcher")}</summary>
        <small className="cx-muted">{t("使用启动器命令运行进程即可启用自动更新：", "Start the process with the launcher command:")} <code>cranibox update launch</code></small>
      </details>
      <span className="cx-sr"> {reason}</span>
    </>;
  }
  return reason;
}


// Compare the same numeric and prerelease components used by the runtime.
function newerVersion(version: string, installed: string) {
  const parts = (v: string) => v.split("+")[0].split(/-(.*)/, 2);
  const [a, preA] = parts(version), [b, preB] = parts(installed);
  const compare = (x: string, y: string) => {
    const left = x.split("."), right = y.split(".");
    for (let i = 0; i < Math.min(left.length, right.length); i++) {
      const l = left[i], r = right[i];
      if (l === r) continue;
      const ln = /^\d+$/.test(l), rn = /^\d+$/.test(r);
      if (ln !== rn) return ln ? -1 : 1;
      if (ln && l.length !== r.length) return l.length - r.length;
      return l > r ? 1 : -1;
    }
    return left.length - right.length;
  };
  const core = compare(a, b);
  return core ? core > 0 : !preA ? !!preB : !!preB && compare(preA, preB) > 0;
}

function UpdateApproval({ node }: { node: string }) {
  const { t } = useApp(), { view, reload } = useRemote();
  const [review, setReview] = useState("");
  const waits = useSyncExternalStore(subscribeAccessWaits, accessWaits);
  const wait = waits.find(w => w.target === node && w.capability === "update" && w.state === "pending");
  const device = view?.devices.find(d => d.node === node);
  const item = device?.requests.find(r => r.request.id === wait?.requestId && r.request.capability === "update");
  if (!wait || !device || !item || !view?.approver.owner_device) return null;
  return <div className="cx-actions">
    <button className="cx-btn primary" onClick={() => setReview(item.request.id)}>{t("在本机审核更新", "Review update here")}</button>
    {review === item.request.id && <RemoteApprovalDialog device={device} item={item} approver={view.approver}
      close={() => setReview("")} decided={() => { setReview(""); void reload(); }} />}
  </div>;
}

/** Remount between peers so an old request cannot update the new panel. */
export function UpdatePanel({ node }: { node: string }) {
  return <DeviceUpdates key={node} node={node} />;
}
function DeviceUpdates({ node }: { node: string }) {
  const { api, t, devices, markServiceRestarting } = useApp();
  const targetName = devices.find(d => d.node_id === node)?.name;
  const [data, setData] = useState<NodeUpdate | null>(null), [status, setStatus] = useState<UpdateStatus | null>(null);
  const channelKey = "cranibox.update.channel." + node, sourceKey = "cranibox.update.source." + node;
  const [channel, setChannel] = useState(() => preference(channelKey, channels));
  const [source, setSource] = useState(() => preference(sourceKey, sources));
  const [watch, setWatch] = useState<Watch | null>(null);
  const [busy, setBusy] = useState(false), [error, setError] = useState(""), [capabilityOff, setCapabilityOff] = useState(false);
  const [restarting, setRestarting] = useState(false), [updated, setUpdated] = useState(false), [timedOut, setTimedOut] = useState(false);
  const [rollback, setRollback] = useState(false), [restartNeeded, setRestartNeeded] = useState(false);
  const alive = useRef(false);
  const path = "/update?node=" + encodeURIComponent(node);
  const begin = useCallback((id: string, target: string | null, phase: UpdatePhase, full = false) => {
    setUpdated(false); setTimedOut(false); setRestarting(false);
    setWatch({ id, target, phase, started: Date.now(), full });
  }, []);
  const load = useCallback(async (check = false, interactive = false, selected: UpdateSource = "auto") => {
    setBusy(true); setError("");
    try {
      const query = check ? "&check=1" + (selected === "auto" ? "" : "&source=" + selected) : "";
      const value = await api.call<NodeUpdate>("GET", path + query, undefined, { background: !interactive });
      if (!alive.current) return;
      setCapabilityOff(false);
      const last = stale(value, value.status) ? null : value.status;
      setData(value); setStatus(last); setTimedOut(false);
      const finished = !!last && (last.phase === "done" || reverted(last)) && confirmed(value, last.to) && (!last.full || value.shell?.version === last.to);
      setUpdated(finished);
      // A manual installation can advance beyond the last updater transaction.
      // A completed record is history once the current runtime is confirmed.
      const completed = last?.phase === "done" && value.runtime.state === "confirmed";
      if (last && !failed(last) && !finished && !completed) begin(last.id, last.to, last.phase, !!last.full);
      else { setWatch(null); setRestarting(false); }
    } catch (problem) {
      if (!alive.current) return;
      const code = problem && typeof problem === "object" && "code" in problem ? String((problem as { code?: unknown }).code) : "";
      const msg = message(problem);
      if (!interactive && (code === "capability_off" || msg === "capability_off")) {
        setCapabilityOff(true);
      } else {
        setError(msg);
      }
    }
    finally { if (alive.current) setBusy(false); }
  }, [api, path, begin]);
  useEffect(() => {
    alive.current = true;
    void load(false, false);
    return () => { alive.current = false; };
  }, [load]);

  useEffect(() => {
    if (!watch) return;
    let stopped = false, timer: ReturnType<typeof setTimeout>;
    let target = watch.target, phase = watch.phase;
    const finish = () => { stopped = true; clearTimeout(timer); clearTimeout(deadline); setWatch(null); setRestarting(false); };
    // A separate deadline also covers a request that never answers during a restart.
    const deadline = setTimeout(() => { finish(); setTimedOut(true); }, Math.max(0, 300000 - (Date.now() - watch.started)));
    async function poll() {
      let current: UpdateStatus | null = null, pollError = "";
      try { current = await api.call<UpdateStatus>("GET", "/update/" + encodeURIComponent(watch!.id) + "?node=" + encodeURIComponent(node)); }
      catch (problem) { pollError = message(problem); }
      if (stopped) return;
      if (current) {
        phase = current.phase; target = current.to || target;
        setStatus(current); setError("");
        if (failed(current)) { finish(); return; }
      }
      // Activation may restart the process before its status response reaches us.
      // Consult the overall endpoint even if the per-update record disappeared.
      // A rollback restarts into the previous version the same way.
      if (phase === "activated" || phase === "done" || phase === "rolled_back" || !current) {
        setRestarting(true);
        if (node === "self") markServiceRestarting("updating");
        try {
          const value = await api.call<NodeUpdate>("GET", path);
          if (stopped) return;
          setData(previous => ({ ...value, available: previous?.available, available_full: previous?.available_full, available_error: previous?.available_error }));
          const last = value.status;
          if (last?.id === watch!.id) {
            setStatus(last); phase = last.phase; target = last.to || target;
            if (failed(last)) { setError(""); finish(); return; }
          }
          if (watch!.full && confirmed(value, target) && value.shell?.version !== target) {
            if (last?.warning || last?.phase === "done" && last.from !== last.to) {
              setError(t("运行时已更新，桌面应用未切换到目标版本。", "Runtime updated, but the desktop app is still on another version."));
              finish(); return;
            }
          } else if (confirmed(value, target)) { setError(""); setUpdated(true); finish(); return; }
          const from = current?.from || last?.from;
          if (value.runtime.version !== target && phase === "done" && value.runtime.state === "confirmed" && value.runtime.version && from && value.runtime.version !== from) {
            // A separate manual installation superseded this completed transaction.
            setError(""); setUpdated(false); finish(); return;
          }
        } catch (problem) { pollError = message(problem); }
        if (stopped) return;
        const activating = phase === "activated" || phase === "done" || phase === "rolled_back";
        // A full update closes this window with the app; a lost connection is expected.
        const expectRestart = activating || watch!.full || (node === "self" && isConnectionLoss(pollError));
        setRestarting(expectRestart);
        if (expectRestart && node === "self") markServiceRestarting("updating");
        setError(expectRestart ? "" : pollError);
      }
      if (!stopped) timer = setTimeout(() => void poll(), 2000);
    }
    timer = setTimeout(() => void poll(), 2000);
    return () => { stopped = true; clearTimeout(timer); clearTimeout(deadline); };
  }, [api, node, path, watch]);

  async function act(action: UpdateRequest["action"], spec?: string, full = false, direct = false) {
    setBusy(true); setError(""); setTimedOut(false); setUpdated(false);
    try {
      if (action === "apply") {
        const withApp = direct ? full : full || fullHere;
        const target = spec || version;
        if (!target) return;
        const body: UpdateRequest = { node, action, spec: target };
        if (withApp) body.full = true;
        if (direct) body.direct = true;
        else if (source !== "auto") body.source = source;
        const result = await api.call<UpdateAccepted>("POST", "/update", body);
        if (!alive.current) return;
        setStatus(null);
        begin(result.id, target, "resolving", withApp);
      } else if (action === "rollback") {
        const result = await api.call<UpdateStatus>("POST", "/update", { node, action } satisfies UpdateRequest);
        if (!alive.current) return;
        setRollback(false); setStatus(result);
        if (!failed(result)) begin(result.id, result.to, result.phase);
      } else {
        const result = await api.call<UpdateAdopted>("POST", "/update", { node, action } satisfies UpdateRequest);
        if (!alive.current) return;
        if (result.needs_restart) {
          setRestartNeeded(true);
          if (inShell()) {
            if (node === "self") markServiceRestarting("restarting");
            await shellCall("restart");
            if (alive.current) setRestarting(true);
          }
        } else await load();
      }
    } catch (problem) { if (alive.current) setError(message(problem)); }
    finally { if (alive.current) setBusy(false); }
  }
  const phases: Record<UpdatePhase, string> = {
    resolving: t("正在解析版本…", "Resolving version…"), downloading: t("正在下载…", "Downloading…"),
    verifying: t("正在验证…", "Verifying…"), staged: t("已准备就绪", "Staged"),
    activated: t("已激活", "Activated"), done: t("已完成", "Done"),
    failed: t("更新失败", "Update failed"), rolled_back: t("已回滚", "Rolled back"),
  };
  const locked = busy || !!watch || restartNeeded;
  const shell = data?.shell;
  const fullHere = !!shell?.can_install && (data?.self ? inShell() : !!data?.remote_full);
  const versions = fullHere ? data?.available_full ?? data?.available : data?.available;
  const version = versions?.[channel];
  const incomplete = fullHere && !!data?.available?.[channel] && !version;
  const newer = !!version && newerVersion(version, data?.runtime.version || data?.version || "0.0.0");
  const channelNames = { latest: t("稳定版", "Stable"), dev: t("开发版", "Development"), next: t("预发布版", "Preview") };
  const sourceNames = { auto: t("自动（npm）", "Automatic (npm)"), npm: t("npm 官方", "npm registry"), npmmirror: t("国内 npm 镜像", "npm mirror (China)"), github: "GitHub Releases" };
  function changeSource(next: UpdateSource) {
    setSource(next);
    store(sourceKey, next);
    setError("");
    if (data?.available || data?.available_error) {
      setData({ ...data, available: null, available_full: null, available_error: null });
      void load(true, true, next);
    }
  }
  const direct = !data?.self && !data?.delegated && data?.direct_release;
  const previousUpdate = status?.phase === "done" && !!data?.runtime.version && data.runtime.version !== status.to;
  const progress = status?.total && status.total > 0 ? Math.max(0, Math.min(100, status.downloaded / status.total * 100)) : undefined;
  return <Card label={t("更新", "Updates")} className="cx-update-panel cx-stack">
    <div className="cx-card-head"><span className="cx-card-icon"><Download size={20} aria-hidden="true" /></span><div className="cx-grow"><h3>{t("更新", "Updates")}{targetName && " · " + targetName}</h3></div></div>
    {node !== "self" && !data?.delegated && busy && <UpdateApproval node={node} />}
    {!data && busy && <p role="status" className="cx-muted">{t("正在读取更新状态…", "Loading update status…")}</p>}
    {error && <Alert action={!locked && <button className="cx-btn small" onClick={() => void load(false, true)}>{t("重试", "Retry")}</button>}>{error}</Alert>}
    {!error && !data && capabilityOff && <p className="cx-muted cx-small">{t("目标设备未开启远程更新权限。如需远程检查或安装更新，请先在对方设备的访问权限中开启「远程更新」。", "Remote updates are turned off on this device. Enable Remote updates in its access settings to check or install updates remotely.")}</p>}
    {timedOut && <Alert>{t("5 分钟内未能确认更新。请检查设备是否在线，然后重试读取状态。", "The update could not be confirmed within 5 minutes. Check that the device is online, then retry loading its status.")} <button className="cx-btn small" onClick={() => void load(false, true)}>{t("重试", "Retry")}</button></Alert>}
    {data && <>
      {data.delegated && <p className="cx-muted cx-small">{t("这台共享设备允许检查更新。每次安装都需要设备所有者批准。", "You can check this shared device for updates. Its owner approves each installation.")}</p>}
      <dl className="cx-facts">
        <div><dt>{t("运行版本", "Running version")}</dt><dd>{data.version}</dd></div>
        <div><dt>{t("平台", "Platform")}</dt><dd>{data.runtime.os} / {data.runtime.arch}</dd></div>
        <div><dt>{t("状态", "State")}</dt><dd>{data.runtime.state === "pending" ? t("等待确认", "Awaiting confirmation") : data.runtime.state === "confirmed" ? t("已确认", "Confirmed") : "—"}</dd></div>
        {shell && <div><dt>{t("桌面应用", "Desktop app")}</dt><dd>{shell.version || "—"}</dd></div>}
      </dl>
      {shell?.outdated && !(fullHere && newer) && <Alert tone="info">{t("桌面应用版本较旧，部分功能需要完整更新。", "The desktop app is older than this version; some features need a full update.")}{" "}
        {fullHere && data.runtime.version
          ? <button className="cx-btn small" disabled={locked || !data.runtime.can_update} onClick={() => void act("apply", data.runtime.version!, true)}>{t("完整更新", "Full update")}</button>
          : <span className="cx-muted">{!data.self ? t("请在那台设备上打开 Cranibox 完成更新。", "Open Cranibox on that device to finish the update.") : shell.reason}</span>}
      </Alert>}
      {!data.runtime.managed && <p className="cx-muted">{node === "self"
        ? t("远程更新需要由 Cranibox 管理版本并在更新后重启设备进程。请先在这台设备上启用远程更新，再重启 Cranibox 使其生效。", "Remote updates require Cranibox to manage versions and restart the device process after updating. Enable remote updates on this device, then restart Cranibox to activate them.")
        : t("远程更新需要由 Cranibox 管理版本。请在那台设备上启用远程更新并重启 Cranibox。", "Remote updates require Cranibox to manage versions. Enable remote updates on that device itself and restart Cranibox.")}</p>}
      {data.runtime.reasons.some(inProgress) && !watch && <p role="status" className="cx-muted cx-small">{data.runtime.state === "pending"
        ? t("新版本已启动，稳定运行约 20 秒后自动确认；确认前不能开始新的更新。", "The new version is running and is confirmed after about 20 seconds of stable operation. A new update can start after that.")
        : t("正在更新，完成前不能开始新的更新。", "An update is in progress. A new update can start after it finishes.")}</p>}
      {!data.runtime.can_update && data.runtime.reasons.some(reason => !inProgress(reason)) && (() => {
        const blockers = data.runtime.reasons.filter(reason => !inProgress(reason));
        return blockers.length === 1 && isLauncherReason(blockers[0])
          ? <Alert tone="info">{renderUpdateReason(blockers[0], t)}</Alert>
          : <Alert tone="warn">{t("这台设备目前无法自行更新。", "This device cannot update itself right now.")}<ul>{blockers.map((reason, index) => <li key={index}>{renderUpdateReason(reason, t)}</li>)}</ul></Alert>;
      })()}
      {direct && <div className="cx-stack">
        <div className="cx-between">
          <div><strong>{t("从本机直传", "Send from this device")}</strong>
            <p className="cx-small cx-muted">{direct.full ? t("桌面应用和运行时", "Desktop and runtime") : t("仅运行时", "Runtime only")} · {(direct.size / 1048576).toFixed(1)} MiB</p>
          </div>
          <button className="cx-btn primary" disabled={locked || !data.runtime.can_update} onClick={() => void act("apply", direct.version, direct.full, true)}>
            {t("直传并更新到 ", "Send and update to ") + direct.version}
          </button>
        </div>
        <span className="cx-small cx-muted">{t("目标设备会验证发布签名，安装后重启 CraniBox。传输期间请保持本机在线。", "Keep this device online. The recipient verifies the release signature and restarts CraniBox after installation.")}</span>
      </div>}
      <div className="cx-update-choices">
        <label className="cx-field">{t("更新频道", "Update channel")}
          <select value={channel} disabled={locked} onChange={event => {
            setChannel(event.target.value as UpdateChannel);
            store(channelKey, event.target.value);
          }}>
            {channels.map(item => <option key={item} value={item}>{channelNames[item]}{versions?.[item] && " · " + versions[item]}</option>)}
          </select>
        </label>
        <label className="cx-field">{t("下载来源", "Download source")}
          <select value={source} disabled={locked} onChange={event => changeSource(event.target.value as UpdateSource)}>
            {sources.map(item => <option key={item} value={item}>{sourceNames[item]}</option>)}
          </select>
        </label>
      </div>
      {data.available_error && <Alert tone="info">{data.available_error === "Target does not support update source selection"
        ? t("目标设备版本较旧，请选择「自动（npm）」或先在目标设备安装新版。", "This device uses an older updater. Select Automatic (npm) or upgrade it locally first.")
        : data.available_error}</Alert>}
      {incomplete && <Alert tone="info">{t("此来源已有运行时，配套的桌面应用尚未就绪。请切换下载来源或稍后重试。", "This source has the runtime but the matching desktop app is unavailable. Choose another source or check again later.")}</Alert>}
      {source === "github" && versions && !version && !incomplete && <p className="cx-muted cx-small">{t("GitHub Releases 暂无该频道的可用安装包。", "GitHub Releases has no package for this channel yet.")}</p>}
      {data.available && version && !newer && <p className="cx-muted cx-small">{t("当前版本已是该频道的最新版本或更高。", "Already at or ahead of this channel.")}</p>}
      {!data.self && !fullHere && shell && <p className="cx-muted cx-small">{t("此设备仅支持远程更新运行时，桌面应用将保留现有版本。", "Remote updates on this device replace only the runtime.")}</p>}
      {fullHere && newer && <p className="cx-muted cx-small">{t("将同时更新桌面应用，完成后 Cranibox 会整体重启。", "The desktop app is updated too; Cranibox then restarts.")}</p>}
      <div className="cx-actions">
        <button className="cx-btn" disabled={locked} onClick={() => void load(true, true, source)}>{t("检查更新", "Check for updates")}</button>
        {data.available && <button className="cx-btn primary" disabled={locked || !data.runtime.can_update || !newer} onClick={() => void act("apply")}>{version ? newer ? t("更新到 " + version, "Update to " + version) : t("已是最新", "Up to date") : t("暂无可用版本", "No version available")}</button>}
        {data.runtime.managed && !data.delegated && <button className="cx-btn" disabled={locked || !data.runtime.can_update} onClick={() => setRollback(true)}>{t("回滚到上一版本", "Roll back")}</button>}
        {node === "self" && !data.runtime.managed && <button className="cx-btn primary" disabled={locked} onClick={() => void act("adopt")}>{t("启用远程更新", "Enable remote updates")}</button>}
      </div>
    </>}
    {(status || watch || updated) && <div className="cx-stack" aria-live="polite">
      <div><Pill tone={failed(status) ? "bad" : updated ? "good" : "info"}>{updated ? (reverted(status) ? t("已回滚", "Rolled back") : t("已更新", "Updated")) : reverted(status) ? t("正在回滚", "Rolling back") : phases[status?.phase || "resolving"]}</Pill>{status && <span className="cx-muted cx-small"> {previousUpdate && t("上次更新：", "Previous update: ")}{status.from || "—"} → {status.to || status.spec}</span>}</div>
      {status?.phase === "downloading" && <progress className="cx-update-progress" aria-label={t("下载进度", "Download progress")} max={100} value={progress} />}
      {status?.warning && <Alert tone="warn">{status.warning}</Alert>}
      {failed(status) && <Alert>{status?.phase === "rolled_back" && <p>{t("新版本没有通过健康检查，已自动恢复。", "The new version was not healthy and was restored automatically.")}</p>}{status?.error?.includes("signed by another identity")
        ? t("桌面签名与已安装的版本不同。请手动安装官方 DMG，首次启动后检查屏幕录制和辅助功能权限。", "The signing identity has changed. Install the official DMG manually, then check Screen Recording and Accessibility permissions.")
        : status?.error?.includes("desktop app: could not resolve")
        ? t("上次更新未能获取同版本的桌面应用。请重新检查更新，或切换下载来源。", "The previous update could not fetch the matching desktop app. Check again or choose another download source.")
        : status?.error || (status?.phase === "failed" ? t("更新失败，请重试。", "The update failed. Please try again.") : "")}</Alert>}
    </div>}
    {restarting && !restartNeeded && <p role="status">{reverted(status)
      ? t("正在重启到上一版本…", "Restarting into the previous version…")
      : watch?.full ? t("正在更新并重启 Cranibox…", "Updating and restarting Cranibox…")
      : t("正在重启，等待设备确认新版本…", "Restarting… waiting for the device to confirm the new version.")}</p>}
    {restartNeeded && <Alert tone="info">{t("已启用远程更新。", "Remote updates are enabled. ")}{inShell() && !error
      ? t("正在重启 Cranibox…", "Restarting Cranibox…")
      : <>{t("请重启设备进程：", "Restart the device process with: ")}<code>cranibox update launch</code></>}</Alert>}
    {rollback && <Sheet title={t("回滚到上一版本？", "Roll back to the previous version?")} t={t} onClose={() => { if (!busy) setRollback(false); }}>
      <p>{t("设备将切换到上一版本并重启，连接会暂时中断。", "The device will switch to the previous version and restart. Its connection will be interrupted briefly.")}</p>
      {error && <Alert>{error}</Alert>}
      <div className="cx-actions"><button className="cx-btn" disabled={busy} onClick={() => setRollback(false)}>{t("取消", "Cancel")}</button><button className="cx-btn danger" disabled={busy} onClick={() => void act("rollback")}>{t("确认回滚", "Confirm rollback")}</button></div>
    </Sheet>}
  </Card>;
}
