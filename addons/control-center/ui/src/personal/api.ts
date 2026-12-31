import { accessFetch, type AccessFetchOptions } from "../access/request";
export type Api = {
  call<T = unknown>(method: string, path: string, body?: unknown, options?: AccessFetchOptions): Promise<T>;
  subscribe?(refresh: () => void): () => void;
};
export type TaskSummary = {
  id: string;
  title: string;
  direction: "incoming" | "outgoing";
  state: string;
  progress: string | null;
  result: string | null;
  questions: { id: string; text: string; answer: string | null }[] | null;
  updated_at: number;
};
export type Pill = {
  state: "connected" | "local" | "attention" | "no_models" | "offline";
  text_key: string;
  models_available: number;
  approvals_pending: number;
};
/** peer: your devices, both ways. controlled: you control it. controller: it controls you.
 * guest: it uses you. host: someone shared it with you. */
export type Relation = "peer" | "controlled" | "controller" | "guest" | "host";
export type PairPurpose = "owner_device" | "guest" | "worker";
/** Every device is an equal peer: online or offline, a connection path and capabilities. */
export type Device = {
  node_id: string;
  name: string;
  kind: string;
  online: boolean;
  path: "direct" | "relay" | "local" | "unknown" | string;
  rtt_ms: number | null;
  /** "device:<node>" while reached through another of your devices. */
  via?: string | null;
  /** "this" marks the local device, "claude" the device holding Claude credentials. */
  badges: string[];
  /** Uses this device but cannot be used from it; see `relation`. */
  guest: boolean;
  /** How this device and the other relate (arrows read "may use"). */
  relation?: Relation;
  same_identity?: boolean;
  caps: Record<string, boolean>;
  /** e.g. "macOS 26.6". */
  os?: string | null;
  os_version?: string | null;
  /** Hardware model, e.g. "Mac16,8". */
  model?: string | null;
  /** Unix seconds when the device last answered. */
  last_seen?: number | null;
};
export type Identity = { code: string; owner_pub: string; recovery: boolean; recovery_kind?: "passphrase" | "code" | null; epoch: number | null; members: number };
export type Approval = {
  id: string;
  kind: string;
  from_node: string | null;
  on_node: string;
  agent: string | null;
  title_key: string;
  title_args: Record<string, string>;
  detail: string | null;
  risk: string;
  created_at: number;
  expires_at: number | null;
  actions: string[];
};
export type Agent = {
  launchOnly?: boolean;
  id: string;
  installed: boolean;
  managed: boolean;
  model: string | null;
  recommended: boolean;
};
export type Model = {
  id: string;
  display: string;
  availability: { kind: string; node?: string; code?: string };
};
export type Account = {
  id: string;
  provider: string;
  label: string;
  kind: string;
  home_node: string;
  sync: boolean;
  enabled_on: string[];
  all_nodes: boolean;
  state: { kind: string; message?: string };
};
export type Preset = { id: string; label: string; region: string[] };
export type Invite = { link: string; qr_svg: string; expires_at: number };
export type Accepted = { flow_id: string; sas: string; purpose?: PairPurpose | null };
export type SignIn = {
  kind: string;
  flow_id: string;
  url: string;
  code?: string;
  expires_at?: number;
};
export type CapabilityId = "terminal" | "desktop" | "computer" | "browser";
export type PermissionState = "restart_required" | "granted" | "denied" | "unknown" | "not_required";
export type CapabilityAction =
  | "install_plan"
  | "install"
  | "reset_permissions"
  | "start"
  | "stop"
  | "enable"
  | "disable"
  | "request_permissions"
  | "open_settings"
  | "use_profile"
  | "refresh";
export type Capability = {
  id: CapabilityId | string;
  provider: {
    kind: string;
    installed: boolean;
    running: boolean;
    version?: string | null;
    detail?: string | null;
  };
  permissions: { id: "screen_recording" | "accessibility" | string; state: PermissionState }[];
  sharing: { enabled: boolean; address?: string | null; mode?: "profile" | "managed" | "address" | null };
  actions: CapabilityAction[];
  error?: string | null;
};
export type Capabilities = { platform: string; items: Capability[] };
export type InstallPlan = {
  plan_id: string;
  commands: string[];
  url?: string | null;
  expires_at?: number | null;
};
export const grantKeys = [
  "exec",
  "terminals",
  "projects",
  "desktop",
  "computer",
  "browser",
  "messages",
  "activity",
  "spaces",
  "llm",
  "vault",
] as const;
export type GrantKey = (typeof grantKeys)[number];
export type Grant = { permissions: Partial<Record<GrantKey, boolean>> };
/** Errors keep their HTTP status so pages can tell "not available yet" apart. */
export class ApiError extends Error {
  constructor(
    message: string,
    readonly status: number,
    readonly code = "",
    readonly body: Record<string, unknown> | null = null,
  ) {
    super(message);
  }
}
export const notAvailable = (error: unknown) =>
  error instanceof ApiError &&
  (error.status === 404 || error.status === 405 || error.code === "not_found");
/** True when a request failed because the local node server is temporarily unreachable
 *  (for example while restarting or upgrading) rather than returning an application error. */
export function isConnectionLoss(problem: unknown): boolean {
  if (!problem) return false;
  if (problem instanceof ApiError) {
    return problem.status === 0 || problem.status === 502 || problem.status === 503 || problem.status === 504;
  }
  if (problem instanceof DOMException && problem.name === "AbortError") return false;
  const text = (problem instanceof Error ? problem.message : String(problem)).trim();
  return /^(load failed|failed to fetch|networkerror|network request failed|fetch failed|the internet connection appears to be offline)/i.test(text)
    || /failed to fetch|load failed|networkerror|econnrefused|econnreset|err_connection/i.test(text);
}
export const agentNames: Record<string, string> = {
  "deepseek-harness": "DeepSeek Harness",
  codex: "Codex",
  "claude-code": "Claude Code",
  pi: "Pi",
  hermes: "Hermes",
  openclaw: "OpenClaw",
  gemini: "Gemini CLI", opencode: "OpenCode", copilot: "GitHub Copilot", qwen: "Qwen Code", kimi: "Kimi CLI", "cursor-agent": "Cursor Agent",
};
export function httpApi(csrf: string): Api {
  return {
    async call<T>(method: string, path: string, body?: unknown, options?: AccessFetchOptions) {
      const response = await accessFetch("/api/v1/app" + path, {
        method,
        credentials: "same-origin",
        headers: {
          "content-type": "application/json",
          "x-workspace-csrf": csrf,
        },
        body: body === undefined ? undefined : JSON.stringify(body),
      }, options);
      const text = await response.text();
      let value: any = null;
      try {
        value = text ? JSON.parse(text) : null;
      } catch {
        if (response.ok) throw new ApiError("Invalid response", response.status);
      }
      if (!response.ok)
        throw new ApiError(
          value?.message || value?.error || value?.code || "Request failed (" + response.status + ")",
          response.status,
          typeof value?.code === "string" ? value.code : typeof value?.error === "string" ? value.error : "",
          value && typeof value === "object" ? value : null,
        );
      return value as T;
    },
    subscribe(refresh) {
      const events = new EventSource("/api/v1/app/events");
      let unloading = false;
      let dropped = false;
      let dropTimer: ReturnType<typeof setTimeout> | undefined;
      const onUnload = () => { unloading = true; clearTimeout(dropTimer); };
      window.addEventListener("beforeunload", onUnload);
      window.addEventListener("pagehide", onUnload);
      for (const type of ["status", "approval", "device", "account", "access"])
        events.addEventListener(type, refresh);
      events.onopen = () => {
        clearTimeout(dropTimer);
        if (dropped) { dropped = false; refresh(); }
      };
      events.onerror = () => {
        if (unloading || document.hidden) return;
        dropped = true;
        clearTimeout(dropTimer);
        dropTimer = setTimeout(() => { if (!unloading && dropped) refresh(); }, 1200);
      };
      return () => {
        clearTimeout(dropTimer);
        window.removeEventListener("beforeunload", onUnload);
        window.removeEventListener("pagehide", onUnload);
        events.close();
      };
    },
  };
}
