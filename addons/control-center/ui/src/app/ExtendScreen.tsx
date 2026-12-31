import { Check, MonitorOff, MonitorUp, Play } from "lucide-react";
import { useCallback, useEffect, useMemo, useState } from "react";
import type { Device } from "../personal/api";
import { request } from "../workspace";
import { inAndroidApp } from "./shell";
import { useApp } from "./store";
import { Alert, DeviceIcon, formatDeviceLabel, isThis, pathLabel, Pill, Sheet } from "./ui";

const EVENT_NAME = "cranibox:open-extend";

type ExtendStatus = {
  ready: boolean;
  virtualDisplays: boolean;
  activeVirtualDisplay: boolean;
  connections?: number;
  activeTarget?: string | null;
};

const PRESETS = [
  { key: "1920x1080", width: 1920, height: 1080, cn: "1920 × 1080（推荐 · 自动适配窗口）", en: "1920 × 1080 (Recommended · Auto-fit)" },
  { key: "2560x1440", width: 2560, height: 1440, cn: "2560 × 1440（2K 清晰）", en: "2560 × 1440 (QHD)" },
  { key: "3840x2160", width: 3840, height: 2160, cn: "3840 × 2160（4K 超清）", en: "3840 × 2160 (4K UHD)" },
] as const;

/** Only desktop devices of the same identity with a real physical monitor can serve as an extended screen. */
export function canExtendToDevice(device: Device): boolean {
  if (isThis(device) || device.same_identity === false) return false;
  if (device.caps.physical_display === false) return false;
  if (device.caps.physical_display === true) return true;
  if (device.caps.desktop === false) return false;
  if (device.kind === "phone" || device.kind === "server") return false;
  const os = (device.os || "").toLowerCase();
  if (os === "android" || os === "ios") return false;
  return os === "macos" || os === "windows";
}

export function openExtendScreen(targetNode?: string) {
  window.dispatchEvent(new CustomEvent(EVENT_NAME, { detail: { targetNode: targetNode || "" } }));
}

export function ExtendScreenSheet() {
  const { t, devices, deviceName, setNotice, refresh } = useApp();
  const [open, setOpen] = useState(false);
  const [selected, setSelected] = useState("");
  const [preset, setPreset] = useState<string>("1920x1080");
  const [fullscreen, setFullscreen] = useState(true);
  const [status, setStatus] = useState<ExtendStatus | null>(null);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");

  const candidates = useMemo(
    () => devices
      .filter(d => !isThis(d) && d.same_identity !== false)
      .sort((a, b) =>
        Number(canExtendToDevice(b)) - Number(canExtendToDevice(a))
        || Number(b.online) - Number(a.online)
        || Number(b.caps.physical_display === true) - Number(a.caps.physical_display === true)
        || (a.name || "").localeCompare(b.name || "")),
    [devices],
  );
  const selectableOnline = useMemo(
    () => candidates.filter(d => d.online && canExtendToDevice(d)),
    [candidates],
  );

  const loadStatus = useCallback(async () => {
    try {
      const value = await request("/api/desktop/extend", { action: "status" }, { timeoutMs: 15000 }) as ExtendStatus;
      setStatus(value);
    } catch {
      setStatus(null);
    }
  }, []);

  useEffect(() => {
    const onOpen = (event: Event) => {
      if (inAndroidApp()) return;
      const custom = event as CustomEvent<{ targetNode?: string }>;
      const preferred = custom.detail?.targetNode || "";
      setError("");
      setOpen(true);
      if (preferred) setSelected(preferred);
      void loadStatus();
    };
    window.addEventListener(EVENT_NAME, onOpen);
    return () => window.removeEventListener(EVENT_NAME, onOpen);
  }, [loadStatus]);

  useEffect(() => {
    if (!open) return;
    if (selected && selectableOnline.some(d => d.node_id === selected)) return;
    if (status?.activeTarget && selectableOnline.some(d => d.node_id === status.activeTarget)) {
      setSelected(status.activeTarget);
      return;
    }
    setSelected(selectableOnline[0]?.node_id || "");
  }, [open, selected, selectableOnline, status?.activeTarget]);

  if (!open) return null;

  const chosen = selectableOnline.find(d => d.node_id === selected);
  const size = PRESETS.find(p => p.key === preset) || PRESETS[0];

  async function startExtend() {
    if (!chosen || !chosen.online || !canExtendToDevice(chosen) || busy) return;
    setBusy(true);
    setError("");
    try {
      await request("/api/desktop/extend", {
        action: "start",
        target: chosen.node_id,
        width: size.width,
        height: size.height,
        fullscreen,
      }, { timeoutMs: 45000 });
      const label = formatDeviceLabel(chosen.name, chosen.node_id, t).label;
      setNotice(t(
        "已将本机屏幕扩展到「" + label + "」。移动本机鼠标跨屏即可操作，物理屏保持正常使用。",
        "Extended this screen to " + label + ". Move your local mouse across the edge to use it.",
      ));
      await loadStatus();
      await refresh();
      setOpen(false);
    } catch (problem) {
      setError(problem instanceof Error ? problem.message : String(problem));
      await loadStatus();
      await refresh();
    } finally {
      setBusy(false);
    }
  }

  async function stopExtend() {
    if (busy) return;
    setBusy(true);
    setError("");
    try {
      await request("/api/desktop/extend", { action: "stop" }, { timeoutMs: 15000 });
      setNotice(t("已断开扩展屏并移除虚拟显示器。", "Stopped extended display and removed virtual screen."));
      await loadStatus();
      await refresh();
    } catch (problem) {
      setError(problem instanceof Error ? problem.message : String(problem));
      await loadStatus();
      await refresh();
    } finally {
      setBusy(false);
    }
  }

  return <Sheet
    title={t("扩展本机屏幕到另一台设备", "Extend this screen to another device")}
    t={t}
    onClose={() => { if (!busy) setOpen(false); }}
  >
    <div className="cx-stack">
      <p className="cx-muted cx-small">
        {t(
          "在本机创建一块独立虚拟屏，并自动在另一台带物理屏幕的电脑上打开。本机物理屏保持正常亮屏（不触发隐私黑屏），鼠标滑出屏幕边缘即可无缝跨屏操作。",
          "Creates a virtual display on this computer and opens it on another computer with a physical monitor. Your local display stays active (no privacy blackout) and your physical mouse slides across seamlessly.",
        )}
      </p>

      {status?.activeVirtualDisplay && <Alert tone="info" action={
        <button type="button" className="cx-btn small" disabled={busy} onClick={() => void stopExtend()}>
          <MonitorOff size={14} aria-hidden="true" />{t("断开扩展屏", "Stop extending")}
        </button>
      }>
        <strong>{t("正在扩展屏幕", "Extended screen active")}</strong>
        {status.activeTarget && <> · {deviceName(status.activeTarget)}</>}
      </Alert>}

      {status && !status.ready && <Alert tone="warn">
        {t(
          "本机尚未开启内置远程桌面服务，请先在「共享与权限 → 远程桌面」开启。",
          "Local built-in remote desktop is not active yet. Enable it under Sharing & permissions → Remote desktop first.",
        )}
      </Alert>}

      {error && <Alert tone="warn">{error}</Alert>}

      <div className="cx-stack" style={{ gap: 6 }}>
        <strong className="cx-small">{t("选择作为扩展屏的目标设备", "Choose target display device")}</strong>
        {candidates.length === 0 ? (
          <p className="cx-muted cx-small">
            {t("还没有其他同身份设备。请先在另一台电脑安装并配对 CraniBox。", "No other paired devices of your identity yet. Pair another computer first.")}
          </p>
        ) : (
          <div className="cx-stack" style={{ gap: 6 }}>
            {candidates.map(item => {
              const info = formatDeviceLabel(item.name, item.node_id, t);
              const eligible = canExtendToDevice(item);
              const disabled = busy || !item.online || !eligible;
              const isSelected = eligible && chosen?.node_id === item.node_id;
              return <button
                key={item.node_id}
                type="button"
                disabled={disabled}
                className={"cx-btn" + (isSelected ? " primary" : "")}
                style={{ justifyContent: "flex-start", textAlign: "left", padding: "10px 12px", width: "100%" }}
                onClick={() => { if (eligible && item.online) setSelected(item.node_id); }}
              >
                <DeviceIcon device={item} size={18} />
                <span className="cx-grow" style={{ display: "flex", flexDirection: "column", gap: 2 }}>
                  <span>{info.label}</span>
                  <small style={{ opacity: 0.78 }}>
                    {!eligible
                      ? t("无物理屏幕 · 不支持作为扩展屏", "No physical display · Not supported")
                      : item.online ? pathLabel(item, t, deviceName) : t("离线", "Offline")}
                  </small>
                </span>
                {status?.activeTarget === item.node_id && <Pill tone="accent">{t("扩展中", "Active")}</Pill>}
                {isSelected && <Check size={16} aria-hidden="true" />}
              </button>;
            })}
          </div>
        )}
      </div>

      <label className="cx-stack" style={{ gap: 4 }}>
        <span className="cx-small"><strong>{t("初始虚拟屏分辨率", "Initial virtual resolution")}</strong></span>
        <select
          className="cx-input"
          disabled={busy}
          value={preset}
          onChange={e => setPreset(e.target.value)}
        >
          {PRESETS.map(p => <option key={p.key} value={p.key}>{t(p.cn, p.en)}</option>)}
        </select>
      </label>

      <label style={{ display: "flex", alignItems: "center", gap: 8, cursor: "pointer" }}>
        <input
          type="checkbox"
          disabled={busy}
          checked={fullscreen}
          onChange={e => setFullscreen(e.target.checked)}
        />
        <span className="cx-small">{t("在目标设备上全屏显示扩展屏", "Open extended display in fullscreen on target device")}</span>
      </label>

      <div className="cx-actions" style={{ justifyContent: "flex-end", marginTop: 4 }}>
        <button type="button" className="cx-btn" disabled={busy} onClick={() => setOpen(false)}>
          {t("取消", "Cancel")}
        </button>
        <button
          type="button"
          className="cx-btn primary"
          disabled={busy || !chosen || !chosen.online || status?.ready === false}
          onClick={() => void startExtend()}
        >
          {busy ? <MonitorUp size={16} aria-hidden="true" /> : <Play size={15} aria-hidden="true" />}
          {busy ? t("正在建立扩展屏…", "Starting extended display…") : t("开始扩展屏幕", "Extend screen")}
        </button>
      </div>
    </div>
  </Sheet>;
}
