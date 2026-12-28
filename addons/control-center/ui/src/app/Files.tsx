import {
  ArrowDownToLine,
  ArrowUpFromLine,
  ArrowLeft,
  ArrowLeftRight,
  Download,
  File,
  Folder,
  FolderPlus,
  Package,
  Pause,
  Pencil,
  Play,
  RefreshCw,
  ShieldCheck,
  Trash2,
  Upload,
  X,
} from "lucide-react";
import { useEffect, useRef, useState } from "react";
import { Link } from "react-router-dom";
import type { Device } from "../personal/api";
import type { NodeUpdate, UpdateStatus } from "../types";
import { useApp } from "./store";
import { Alert, Card, Empty, isThis, Sheet } from "./ui";
import {
  bytes,
  clearHistory,
  control,
  dropped,
  exchange,
  getFile,
  join,
  list,
  reason,
  send,
  useJobs,
  type Entry,
  type Rights,
} from "./transfers";
import "./files.css";

export function TransferLink() {
  const { t } = useApp(),
    active = useJobs().filter((j) => j.state === "active" || j.state === "queued");
  return (
    <Link to="/app/transfers" className="cx-btn">
      <ArrowLeftRight size={16} />
      {t("传输中心", "Transfers")}
      {active.length > 0 ? " · " + active.length : ""}
    </Link>
  );
}
function Queue({ node }: { node?: string }) {
  const { t, deviceName } = useApp();
  const jobs = useJobs().filter((j) => !node || j.node === node);
  const labels = {
    active: t("传输中", "Transferring"),
    queued: t("排队中", "Queued"),
    paused: t("已暂停", "Paused"),
    failed: t("失败", "Failed"),
    done: t("已完成", "Completed"),
    canceled: t("已取消", "Canceled"),
  };
  if (!jobs.length)
    return node ? null : (
      <Empty
        icon={ArrowLeftRight}
        title={t("还没有文件传输", "No transfers yet")}
        actions={
          <Link to="/app/devices" className="cx-btn">
            {t("选择设备", "Choose a device")}
          </Link>
        }
      >
        {t("将文件拖到设备卡片，或打开设备的文件页。", "Drop files on a device or open its Files tab.")}
      </Empty>
    );
  return (
    <Card label={t("文件传输", "File transfers")}>
      <div className="cx-card-head">
        <h3 className="cx-grow">{t("文件传输", "File transfers")}</h3>
        {node ? (
          <TransferLink />
        ) : (
          <button className="cx-btn small ghost" onClick={clearHistory}>
            {t("清除历史", "Clear history")}
          </button>
        )}
      </div>
      {(node ? jobs.slice(0, 4) : jobs).map((job) => {
        const Icon = job.direction === "send" ? ArrowUpFromLine : ArrowDownToLine;
        const active = job.state === "active" || job.state === "queued",
          finished = job.state === "done" || job.state === "canceled";
        return (
          <div className="cb-file-line" key={job.id}>
            <span className="cx-card-icon small">
              <Icon size={17} />
            </span>
            <div className="cx-grow">
              <strong>{job.path}</strong>
              <div className="cx-muted cx-small">
                {deviceName(job.node)} · {labels[job.state]} · {bytes(job.done)} / {bytes(job.size)}
                {job.speed > 0 && active
                  ? " · " + bytes(job.speed) + "/s · " + Math.ceil((job.size - job.done) / job.speed) + " s"
                  : ""}
                {finished ? " · " + new Date(job.time).toLocaleString() : ""}
              </div>
              {!finished && <progress max={job.size || 1} value={job.done} />}
              {job.error && job.state === "failed" && <small role="alert">{job.error}</small>}
            </div>
            {!finished && (
              <>
                <button
                  className="cx-icon-btn"
                  aria-label={active ? t("暂停", "Pause") : t("继续传输", "Resume")}
                  onClick={() => control(job, active ? "paused" : "queued")}
                >
                  {active ? <Pause size={16} /> : <Play size={16} />}
                </button>
                <button
                  className="cx-icon-btn"
                  aria-label={t("取消传输", "Cancel transfer")}
                  onClick={() => control(job, "canceled")}
                >
                  <X size={16} />
                </button>
              </>
            )}
          </div>
        );
      })}
    </Card>
  );
}
export function Transfers() {
  const { t, devices, api, deviceName } = useApp();
  const [incoming, setIncoming] = useState<
    { peer: string; path: string; action: string; size: number; time: number }[]
  >([]);
  const [updates, setUpdates] = useState<{ node: string; status: UpdateStatus }[]>([]);
  const ids = ["self", ...devices.filter((d) => !isThis(d) && d.same_identity && d.online).map((d) => d.node_id)].join(
    ",",
  );
  useEffect(() => {
    let stop = false,
      timer: number;
    const check = async () => {
      void api
        .call<{ entries: typeof incoming }>("POST", "/exchange", { action: "history" }, { background: true })
        .then((r) => {
          if (!stop && Array.isArray(r.entries)) setIncoming(r.entries);
        })
        .catch(() => {});
      const results = await Promise.all(
        ids.split(",").map(async (node) => {
          try {
            const { status } = await api.call<NodeUpdate>(
              "GET",
              "/update?node=" + encodeURIComponent(node),
              undefined,
              { background: true },
            );
            return status ? [{ node, status }] : [];
          } catch {
            return [];
          }
        }),
      );
      if (!stop) {
        setUpdates(results.flat());
        timer = window.setTimeout(check, 5000);
      }
    };
    void check();
    return () => {
      stop = true;
      clearTimeout(timer);
    };
  }, [api, ids]);
  return (
    <div className="cx-stack loose">
      <div className="cx-page-head">
        <h1>{t("传输中心", "Transfers")}</h1>
        <Link className="cx-btn" to="/app/devices">
          {t("设备", "Devices")}
        </Link>
      </div>
      <Queue />
      {incoming.length > 0 && (
        <Card>
          <h3>{t("其他设备在本机的操作", "Activity on this device")}</h3>
          {incoming.map((e, i) => (
            <div className="cb-file-line" key={i}>
              <Folder size={18} />
              <div className="cx-grow">
                <strong>{e.path}</strong>
                <p className="cx-muted cx-small">
                  {deviceName(e.peer)} ·{" "}
                  {
                    (
                      {
                        chunk: t("已接收", "Received"),
                        read: t("已读取", "Read"),
                        remove: t("已删除", "Deleted"),
                        move: t("已移动", "Moved"),
                        mkdir: t("新建文件夹", "Created folder"),
                      } as Record<string, string>
                    )[e.action]
                  }{" "}
                  · {bytes(e.size)} · {new Date(e.time * 1000).toLocaleString()}
                </p>
              </div>
            </div>
          ))}
        </Card>
      )}
      {updates.length > 0 && (
        <Card>
          <h3>{t("节点更新", "Device updates")}</h3>
          {updates.map(({ node, status: s }) => (
            <div key={node} className="cb-file-line">
              <Package size={18} />
              <div className="cx-grow">
                <strong>
                  {node === "self" ? t("本机", "This device") : deviceName(node)} · {s.to || s.spec}
                </strong>
                <p className="cx-muted cx-small">
                  {s.phase} · {bytes(s.downloaded)}
                  {s.total ? " / " + bytes(s.total) : ""}
                </p>
                {s.phase === "downloading" && <progress max={s.total || 1} value={s.downloaded} />}
              </div>
              <Link className="cx-btn small" to={node === "self" ? "/app/settings" : "/app/device/" + node}>
                {t("详情", "Details")}
              </Link>
            </div>
          ))}
        </Card>
      )}
    </div>
  );
}
export function FilePermissions({ peer }: { peer?: string }) {
  const { t, devices, deviceName } = useApp();
  const [selected, setSelected] = useState("");
  const peers = devices.filter(d => !isThis(d));
  const node = peer || peers.find(d => d.node_id === selected)?.node_id || peers[0]?.node_id;
  return <Card className="cx-stack" label={t("文件传输权限", "File transfer permissions")}>
    <h2>{t("文件传输权限", "File transfer permissions")}</h2>
    {!peer && node && <label className="cx-field">{t("允许哪台设备访问本机", "Device accessing this machine")}
      <select value={node} onChange={event => setSelected(event.target.value)}>
        {peers.map(d => <option key={d.node_id} value={d.node_id}>{deviceName(d.node_id)}</option>)}
      </select>
    </label>}
    {node ? <Sharing key={node} node={node} /> : <p className="cx-muted">{t("配对设备后可按设备授权。", "Pair a device to grant folder access.")}</p>}
  </Card>;
}
function Sharing({ node }: { node: string }) {
  const { api, t, deviceName } = useApp();
  const [saved, setSaved] = useState(false);
  const [policy, setPolicy] = useState<{ rights: Rights; folder: string }>(),
    [draft, setDraft] = useState<Rights>(),
    [busy, setBusy] = useState(false),
    [error, setError] = useState("");
  useEffect(() => {
    let stale = false;
    exchange<{ rights: Rights; folder: string }>(api, node, "policy")
      .then((p) => {
        if (!stale) {
          setPolicy(p);
          setDraft(p.rights);
        }
      })
      .catch((e) => {
        if (!stale) setError(reason(e));
      });
    return () => {
      stale = true;
    };
  }, [node, api]);
  const options: [keyof Rights, string, string][] = [
    ["receive", t("接收文件", "Receive"), t("只允许向 Inbox 投递新文件。", "Accept new files in Inbox only.")],
    ["read", t("读取", "Read"), t("浏览和下载此目录中的文件。", "Browse and download from this folder.")],
    ["write", t("写入", "Write"), t("新建文件夹、上传和替换文件。", "Create folders, upload and replace files.")],
    [
      "manage",
      t("管理", "Manage"),
      t("移动、重命名和删除文件或空文件夹。", "Move, rename and delete files or empty folders."),
    ],
  ];
  async function save() {
    setBusy(true);
    setError("");
    try {
      const p = await exchange<{ rights: Rights; folder: string }>(api, node, "save", { rights: draft });
      setPolicy(p);
      setDraft(p.rights);
      setSaved(true);
    } catch (e) {
      setError(reason(e));
    } finally {
      setBusy(false);
    }
  }
  return (
    <div className="cx-stack">
      <div className="cx-card-head">
        <span className="cx-card-icon">
          <ShieldCheck size={20} />
        </span>
        <div>
          <h3>{t("本机共享给 ", "Share from here with ") + deviceName(node)}</h3>
          <p className="cx-muted cx-small">
            {t(
              "权限只对这个独立目录生效，不授予终端或命令执行权限。",
              "These permissions apply only to this folder. They do not grant shell access.",
            )}
          </p>
        </div>
      </div>
      {policy && draft && (
        <>
          <code className="cb-file-path">{policy.folder}</code>
          <div className="cx-grid two">
            {options.map(([key, title, detail]) => (
              <label className="cb-file-right" key={key}>
                <input
                  type="checkbox"
                  disabled={busy}
                  checked={draft[key]}
                  onChange={(e) => { setSaved(false); setDraft({ ...draft, [key]: e.target.checked }); }}
                />
                <span>
                  <strong>{title}</strong>
                  <small>{detail}</small>
                </span>
              </label>
            ))}
          </div>
          <div className="cx-actions">
            <button
              className="cx-btn primary"
              disabled={busy || options.every(([key]) => policy.rights[key] === draft[key])}
              onClick={() => void save()}
            >
              {t("保存共享权限", "Save sharing")}
            </button>
          </div>
        </>
      )}
      {saved && <span role="status">{t("已保存文件权限", "File permissions saved")}</span>}
      {error && <p role="alert" className="cx-muted cx-small">{error}</p>}
    </div>
  );
}

export function Files({ device }: { device: Device }) {
  const { api, t } = useApp(),
    node = device.node_id;
  const [path, setPath] = useState(""),
    [entries, setEntries] = useState<Entry[]>([]),
    [rights, setRights] = useState<Rights>(),
    [error, setError] = useState(""),
    [rev, setRev] = useState(0),
    [busy, setBusy] = useState(false);
  const [dialog, setDialog] = useState<{ action: "mkdir" | "move" | "remove"; path: string }>(),
    [target, setTarget] = useState(""),
    [replace, setReplace] = useState(false);
  const input = useRef<HTMLInputElement>(null),
    folder = useRef<HTMLInputElement>(null);
  const jobs = useJobs(),
    last = jobs.find((j) => j.node === node && j.direction === "send" && j.state === "done")?.id;
  const local = isThis(device);
  useEffect(() => {
    if (local || !device.online) return;
    let stale = false;
    setBusy(true);
    setError("");
    setEntries([]);
    void (async () => {
      try {
        const result = await exchange<{ rights: Rights }>(api, node, "info");
        if (stale) return;
        setRights(result.rights);
        if (result.rights.read) {
          const rows = await list(api, node, path);
          if (!stale) setEntries(rows);
        }
      } catch (e) {
        if (!stale) setError(reason(e));
      } finally {
        if (!stale) setBusy(false);
      }
    })();
    return () => {
      stale = true;
    };
  }, [api, node, rev, path, last, device.online, local]);
  const upload = (files: File[]) => {
    if (rights?.write || rights?.receive)
      send(api, node, files, rights.write ? path : "Inbox", !!rights.write && replace);
  };
  const edit = (action: "move" | "mkdir" | "remove", item = "") => {
    setTarget(action === "move" ? item : "");
    setDialog({ action, path: item });
  };
  const execute = async () => {
    if (!dialog) return;
    setBusy(true);
    try {
      await exchange(api, node, dialog.action, {
        path: dialog.action === "mkdir" ? join(path, target) : dialog.path,
        to: dialog.action === "move" ? target : "",
      });
      setRev((x) => x + 1);
    } catch (e) {
      setError(reason(e));
    } finally {
      setBusy(false);
      setDialog(undefined);
    }
  };
  if (local)
    return (
      <Card>
        <p>
          {t(
            "在「本机权限 → 文件传输权限」中选择设备和共享范围。",
            "Choose a peer under Permissions → File transfer permissions.",
          )}
        </p>
        <TransferLink />
      </Card>
    );
  return (
    <div className="cx-stack loose">
      <Card className="cx-stack">
        <div className="cx-card-head">
          <div className="cx-grow">
            <h3>{device.name}</h3>
            <p className="cx-muted cx-small">{t("对方共享给本机的文件", "Files shared with this device")}</p>
          </div>
          <button
            className="cx-icon-btn"
            aria-label={t("刷新目录", "Refresh folder")}
            disabled={busy}
            onClick={() => setRev((x) => x + 1)}
          >
            <RefreshCw size={16} />
          </button>
          <TransferLink />
        </div>
        {!device.online ? (
          <Alert>{t("设备离线", "Device offline")}</Alert>
        ) : (
          <>
            {error && (
              <Alert tone="warn">
                {error.includes("404")
                  ? t(
                      "对方版本尚未支持文件页，请先更新对方的 CraniBox。",
                      "Update CraniBox on the other device to enable Files.",
                    )
                  : error}
              </Alert>
            )}
            {rights && (rights.write || rights.receive) && (
              <div
                className="cb-file-drop"
                onDragOver={(e) => e.preventDefault()}
                onDrop={(e) => {
                  e.preventDefault();
                  void dropped(e.dataTransfer)
                    .then(upload)
                    .catch((e) => setError(reason(e)));
                }}
              >
                <Upload size={22} />
                <strong>{t("拖入文件或文件夹", "Drop files or folders here")}</strong>
                <small className="cx-muted">{t("发送到 ", "Send to ") + (rights.write ? "/" + path : "/Inbox")}</small>
                <input
                  hidden
                  multiple
                  type="file"
                  ref={input}
                  aria-label={t("选择文件", "Choose files")}
                  onChange={(e) => {
                    upload(Array.from(e.target.files || []));
                    e.target.value = "";
                  }}
                />
                <input
                  hidden
                  multiple
                  type="file"
                  ref={folder}
                  {...{ webkitdirectory: "" }}
                  aria-label={t("选择文件夹", "Choose folder")}
                  onChange={(e) => {
                    upload(Array.from(e.target.files || []));
                    e.target.value = "";
                  }}
                />
                <div className="cx-actions">
                  <button className="cx-btn primary small" onClick={() => input.current?.click()}>
                    {t("发送文件", "Send files")}
                  </button>
                  <button className="cx-btn small" onClick={() => folder.current?.click()}>
                    {t("发送文件夹", "Send folder")}
                  </button>
                </div>
                {rights.write && (
                  <label className="cx-small">
                    <input type="checkbox" checked={replace} onChange={(e) => setReplace(e.target.checked)} />
                    {t("替换同名文件", "Replace existing files")}
                  </label>
                )}
              </div>
            )}
            {rights && !rights.read && !rights.write && !rights.receive && (
              <Alert>
                {t(
                  "需在对方设备的「设置 → 能力与权限 → 文件传输权限」中选中本机并授权。",
                  "On the other device, grant this device access in Settings → Capabilities → File transfer permissions.",
                )}
              </Alert>
            )}
            {rights?.read && (
              <div>
                <div className="cx-actions">
                  <button
                    className="cx-icon-btn"
                    aria-label={t("上一级", "Parent folder")}
                    disabled={!path}
                    onClick={() => setPath(path.split("/").slice(0, -1).join("/"))}
                  >
                    <ArrowLeft size={17} />
                  </button>
                  <strong className="cx-grow">/{path}</strong>
                  {rights.write && (
                    <button className="cx-btn small" onClick={() => edit("mkdir")}>
                      <FolderPlus size={16} />
                      {t("新建文件夹", "New folder")}
                    </button>
                  )}
                </div>
                {!busy && !entries.length && !error && (
                  <p className="cx-muted cx-small">{t("此目录为空", "This folder is empty")}</p>
                )}
                {entries.map((e) => {
                  const full = join(path, e.name);
                  return (
                    <div className="cb-file-line" key={e.name}>
                      {e.folder ? <Folder size={18} /> : <File size={18} />}
                      <div className="cx-grow">
                        {e.folder ? (
                          <button className="cb-file-name" onClick={() => setPath(full)}>
                            {e.name}
                          </button>
                        ) : (
                          <>
                            <strong>{e.name}</strong>
                            <small>{bytes(e.size)}</small>
                          </>
                        )}
                      </div>
                      <button
                        className="cx-icon-btn"
                        aria-label={t("下载 ", "Download ") + e.name}
                        onClick={() => getFile(api, node, full, e)}
                      >
                        <Download size={16} />
                      </button>
                      {rights.manage && (
                        <>
                          <button
                            className="cx-icon-btn"
                            aria-label={t("移动或重命名 ", "Move or rename ") + e.name}
                            onClick={() => edit("move", full)}
                          >
                            <Pencil size={16} />
                          </button>
                          <button
                            className="cx-icon-btn"
                            aria-label={t("删除 ", "Delete ") + e.name}
                            onClick={() => edit("remove", full)}
                          >
                            <Trash2 size={16} />
                          </button>
                        </>
                      )}
                    </div>
                  );
                })}
              </div>
            )}
            {busy && (
              <p role="status" className="cx-muted">
                {t("正在读取…", "Loading…")}
              </p>
            )}
          </>
        )}
      </Card>
      <Queue node={node} />

      {dialog && (
        <Sheet
          title={
            dialog.action === "mkdir"
              ? t("新建文件夹", "New folder")
              : dialog.action === "remove"
                ? t("确认删除", "Confirm deletion")
                : t("移动或重命名", "Move or rename")
          }
          t={t}
          onClose={() => setDialog(undefined)}
        >
          <form
            className="cx-stack"
            onSubmit={(e) => {
              e.preventDefault();
              void execute();
            }}
          >
            {dialog.action === "remove" ? (
              <p>
                {t("删除后无法撤销。", "This cannot be undone. ")}
                {dialog.path}
              </p>
            ) : (
              <label className="cx-stack">
                {dialog.action === "mkdir"
                  ? t("名称", "Name")
                  : t("相对于共享目录的目标路径", "Destination relative to the shared folder")}
                <input className="cx-input" required value={target} onChange={(e) => setTarget(e.target.value)} />
              </label>
            )}
            <button className={"cx-btn " + (dialog.action === "remove" ? "danger" : "primary")} disabled={busy}>
              {t("确认", "Confirm")}
            </button>
          </form>
        </Sheet>
      )}
    </div>
  );
}
