import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from "react";
import { isConnectionLoss, type Account, type Agent, type Api, type Approval, type Device, type Model, type Pill, type Preset } from "../personal/api";
import { inShell, shellCall } from "./shell";
import type { Translate } from "./ui";
import type { Preferences } from "../types";
import type { AccessView } from "../access/types";
import { offlineNodes } from "../access/request";

export type ServiceRestartReason = "updating" | "restarting" | "reconnecting";
export type ServiceState =
  | { kind: "online" }
  | { kind: "restarting"; reason: ServiceRestartReason; since: number };

export function stored(key: string, fallback: string) {
  try { return localStorage.getItem(key) || fallback; } catch { return fallback; }
}
export function store(key: string, value: string) {
  try { localStorage.setItem(key, value); } catch { /* Browser storage is optional. */ }
}
export type Theme = "light" | "dark" | "system";
/** Remember interface choices on the node; older servers without the route just ignore them. */
export async function savePreferences(api: Api, change: Preferences) {
  try {
    const saved = await api.call<Preferences>("PUT", "/preferences", change);
    if (window.workspaceWeb) window.workspaceWeb.preferences = saved;
  } catch { /* Browser storage still holds the choice. */ }
}
export function resolvedTheme(theme: Theme) {
  return theme === "system" ? (matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light") : theme;
}
export type AppState = {
  api: Api; t: Translate; locale: string; setLocale: (locale: string) => void;
  theme: Theme; setTheme: (theme: Theme) => void;
  status: Pill | null; devices: Device[]; approvals: Approval[]; agents: Agent[];
  access: AccessView | null; accessError: string;
  serviceState: ServiceState;
  markServiceRestarting: (reason: Exclude<ServiceRestartReason, "reconnecting">) => void;
  models: Model[]; accounts: Account[]; presets: Preset[];
  loading: boolean; error: string; busy: boolean; notice: string;
  setNotice: (value: string) => void; setError: (value: string) => void;
  refresh: () => Promise<void>; run: (action: () => Promise<unknown>) => Promise<void>;
  thisDevice?: Device; deviceName: (node: string) => string;
  openExternal: (url: string) => Promise<void>;
  pairing: boolean; setPairing: (open: boolean) => void;
};
const Context = createContext<AppState | null>(null);
export function useOptionalApp() {
  return useContext(Context);
}
/** A device's name wherever an identifier would otherwise be shown; unknown devices get a short id. */
export function useNodeName() {
  const app = useContext(Context);
  return useCallback((node?: string | null) => {
    if (!node) return "";
    const known = app?.devices.find(device => device.node_id === node)?.name;
    if (known && known !== node) return known;
    const short = node.match(/^node-([0-9a-f]{6})[0-9a-f]{10,}$/i);
    return short ? (document.documentElement.lang.startsWith("zh") ? "设备 #" : "Device #") + short[1].toLowerCase() : node;
  }, [app?.devices]);
}
export function NodeName({ id }: { id?: string | null }) {
  const name = useNodeName();
  return id ? <span title={id}>{name(id)}</span> : null;
}
export function useApp() {
  const value = useContext(Context);
  if (!value) throw Error("App state provider missing");
  return value;
}
export function AppProvider({ api, language, openExternal, onLocale, children }: { api: Api; language: string; openExternal?: (url: string) => Promise<unknown>; onLocale?: (locale: string) => void; children: ReactNode }) {
  const [locale, setLocaleState] = useState(language);
  const [theme, setThemeState] = useState<Theme>(() => window.workspaceWeb?.preferences?.theme || stored("cranibox.theme", "system") as Theme);
  const t = useCallback<Translate>((zh, en) => (locale.startsWith("zh") ? zh : en), [locale]);
  const [status, setStatus] = useState<Pill | null>(null), [devices, setDevices] = useState<Device[]>([]),
    [approvals, setApprovals] = useState<Approval[]>([]), [agents, setAgents] = useState<Agent[]>([]),
    [models] = useState<Model[]>([]), [accounts] = useState<Account[]>([]),
    [presets] = useState<Preset[]>([]);
  const [loading, setLoading] = useState(true), [busy, setBusy] = useState(false), [error, setError] = useState(""), [notice, setNotice] = useState("");
  const [pairing, setPairing] = useState(false);
  const [access, setAccess] = useState<AccessView | null>(null), [accessError, setAccessError] = useState("");
  const [serviceState, setServiceState] = useState<ServiceState>({ kind: "online" });
  const serviceStateRef = useRef<ServiceState>({ kind: "online" });
  const noticeTimerRef = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);
  const updateServiceState = useCallback((next: ServiceState) => {
    serviceStateRef.current = next;
    setServiceState(next);
  }, []);
  const markServiceRestarting = useCallback((reason: Exclude<ServiceRestartReason, "reconnecting">) => {
    setError("");
    setAccessError("");
    const current = serviceStateRef.current;
    updateServiceState({
      kind: "restarting",
      reason,
      since: current.kind === "restarting" ? current.since : Date.now(),
    });
  }, [updateServiceState]);
  const refreshing = useRef<Promise<void> | null>(null);
  const refresh = useCallback(() => {
    if (refreshing.current) return refreshing.current;
    const pending = (async () => {
      let accessProblem: unknown = null;
      const results = await Promise.allSettled([
        api.call<AccessView>("GET", "/access").then(value => {
          if (value && Array.isArray(value.peers)) { setAccess(value); setAccessError(""); }
        }).catch(problem => { accessProblem = problem; }),
        api.call<Pill>("GET", "/status").then(setStatus),
        api.call<Device[]>("GET", "/devices").then(setDevices),
        api.call<Approval[]>("GET", "/approvals").then(setApprovals),
        api.call<Agent[]>("GET", "/agents").then(setAgents),
      ]);
      const rejected = results.filter((result): result is PromiseRejectedResult => result.status === "rejected");
      const allReasons: unknown[] = [...rejected.map(item => item.reason), ...(accessProblem ? [accessProblem] : [])];
      const connectionLost = allReasons.length > 0 && allReasons.every(isConnectionLoss);
      if (connectionLost) {
        // Local service is restarting or temporarily unreachable: show calm unified status instead of raw "Load failed" alerts.
        setError("");
        setAccessError("");
        const prev = serviceStateRef.current;
        if (prev.kind !== "restarting") {
          updateServiceState({ kind: "restarting", reason: "reconnecting", since: Date.now() });
        }
      } else {
        const prev = serviceStateRef.current;
        if (prev.kind === "restarting" && rejected.length === 0) {
          const elapsed = Date.now() - prev.since;
          updateServiceState({ kind: "online" });
          if (elapsed >= 1200) {
            const recovered = prev.reason === "updating"
              ? t("本机服务已升级并恢复连接。", "This device’s service has updated and reconnected.")
              : t("已重新连接到本机服务。", "Reconnected to this device’s service.");
            setNotice(recovered);
            clearTimeout(noticeTimerRef.current);
            noticeTimerRef.current = setTimeout(() => {
              setNotice(current => (current === recovered ? "" : current));
            }, 4000);
          }
        }
        if (accessProblem) {
          setAccessError(isConnectionLoss(accessProblem) ? "" : accessProblem instanceof Error ? accessProblem.message : String(accessProblem));
        }
        const realFailure = rejected.find(result => !isConnectionLoss(result.reason));
        setError(realFailure ? String(realFailure.reason instanceof Error ? realFailure.reason.message : realFailure.reason) : "");
      }
      setLoading(false);
    })().finally(() => { refreshing.current = null; });
    refreshing.current = pending;
    return pending;
  }, [api, t, updateServiceState]);
  useEffect(() => () => clearTimeout(noticeTimerRef.current), []);
  useEffect(() => {
    void refresh();
    const timer = setInterval(() => { if (!document.hidden) void refresh(); }, 10000);
    return () => clearInterval(timer);
  }, [refresh]);
  // While reconnecting/restarting, probe quickly so the UI recovers immediately once the service is back.
  useEffect(() => {
    if (serviceState.kind !== "restarting") return;
    let active = true;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const schedule = () => {
      if (!active) return;
      const elapsed = Date.now() - serviceState.since;
      const delay = elapsed < 15000 ? 1500 : 3000;
      timer = setTimeout(() => {
        if (!active) return;
        if (document.hidden) { schedule(); return; }
        void refresh().finally(schedule);
      }, delay);
    };
    schedule();
    return () => { active = false; clearTimeout(timer); };
  }, [serviceState, refresh]);
  useEffect(() => api.subscribe?.(() => { void refresh(); }), [api, refresh]);
  useEffect(() => { offlineNodes.clear(); for (const device of devices) if (!device.online && !device.badges.includes("this")) offlineNodes.add(device.node_id); }, [devices]);
  useEffect(() => {
    const apply = () => { document.documentElement.dataset.theme = resolvedTheme(theme); };
    apply();
    store("cranibox.theme", theme);
    if (theme !== "system") return;
    const query = matchMedia("(prefers-color-scheme: dark)");
    query.addEventListener("change", apply);
    return () => query.removeEventListener("change", apply);
  }, [theme]);
  const run = useCallback(async (action: () => Promise<unknown>) => {
    setBusy(true); setError("");
    try { await action(); await refresh(); }
    catch (problem) {
      if (isConnectionLoss(problem)) {
        const prev = serviceStateRef.current;
        if (prev.kind !== "restarting") {
          updateServiceState({ kind: "restarting", reason: "reconnecting", since: Date.now() });
        }
      } else {
        setError(problem instanceof Error ? problem.message : String(problem));
      }
    }
    finally { setBusy(false); }
  }, [refresh, updateServiceState]);
  const setLocale = useCallback((next: string) => {
    const system = next === "system";
    if (system) {
      try { localStorage.removeItem("cranibox.language"); } catch {}
    } else {
      store("cranibox.language", next);
      setLocaleState(next);
    }
    const pref = system ? null : (next === "en" ? "en" : "zh-cn");
    const syncTray = inShell() ? shellCall("set_language", { language: pref ?? "system" }).catch(() => undefined) : Promise.resolve();
    void Promise.allSettled([savePreferences(api, { language: pref }), syncTray]).finally(() => onLocale?.(next));
  }, [api, onLocale]);
  const setTheme = useCallback((next: Theme) => {
    setThemeState(next);
    void savePreferences(api, { theme: next });
  }, [api]);
  const value = useMemo<AppState>(() => {
    // Hub-era servers may still send a "hub" badge; peers are equal, so it is ignored.
    const peers = devices.map(device => ({ ...device, badges: device.badges.filter(badge => badge !== "hub") }));
    const thisDevice = peers.find(device => device.badges.includes("this"));
    return {
      api, t, locale, setLocale, theme, setTheme, status, devices: peers, approvals, agents, models, accounts, presets, access, accessError,
      serviceState, markServiceRestarting,
      loading, error, busy, notice, setNotice, setError, refresh, run, thisDevice, pairing, setPairing,
      deviceName: node => peers.find(device => device.node_id === node)?.name || node,
      openExternal: async url => {
        if (!/^https?:\/\//i.test(url)) throw Error(t("无效的链接", "Invalid link"));
        if (openExternal) await openExternal(url);
        else window.open(url, "_blank", "noopener,noreferrer");
      },
    };
  }, [api, t, locale, setLocale, theme, setTheme, status, devices, approvals, agents, models, accounts, presets, access, accessError, serviceState, markServiceRestarting, loading, error, busy, notice, refresh, run, openExternal, pairing]);
  return <Context.Provider value={value}>{children}</Context.Provider>;
}
