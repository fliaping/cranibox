import { Check, CircleAlert, Copy, ExternalLink, Power, RefreshCw, ShieldAlert } from "lucide-react";
import { useCallback, useEffect, useRef, useState } from "react";
import { shellCall, type UnattendedCheckState, type UnattendedStatus } from "./shell";
import { useApp } from "./store";
import { Alert, Card, Pill, type Translate } from "./ui";

function statePill(state: UnattendedCheckState, t: Translate) {
  if (state === "ready") return <Pill tone="good" icon={Check}>{t("已就绪", "Ready")}</Pill>;
  if (state === "blocked") return <Pill tone="bad" icon={ShieldAlert}>{t("受阻止", "Blocked")}</Pill>;
  if (state === "action_needed") return <Pill tone="warn" icon={CircleAlert}>{t("待设置", "Action needed")}</Pill>;
  return <Pill>{t("请核对", "Check manually")}</Pill>;
}

function dmLabel(manager: string | undefined) {
  return ({ sddm: "SDDM (KDE)", gdm: "GDM (GNOME)", lightdm: "LightDM" } as Record<string, string>)[manager || ""] || manager || "Linux";
}

function CopyCommand({ command, label, t }: { command: string; label: string; t: Translate }) {
  const [copied, setCopied] = useState(false);
  return <div className="cx-unattended-cmd">
    <div className="cx-plan"><pre aria-label={label}>{command}</pre></div>
    <button type="button" className="cx-btn small" onClick={() => void navigator.clipboard.writeText(command).then(() => setCopied(true), () => setCopied(false))}>
      <Copy size={13} aria-hidden="true" />{copied ? t("已复制", "Copied") : t("复制命令", "Copy command")}
    </button>
  </div>;
}

export function isUnattendedStatus(value: unknown): value is UnattendedStatus {
  if (!value || typeof value !== "object") return false;
  const record = value as Record<string, unknown>;
  return typeof record.platform === "string" && typeof record.autologin === "object" && record.autologin !== null;
}

export function UnattendedSettings({
  autostartOn,
  onEnableAutostart,
}: {
  autostartOn?: boolean;
  onEnableAutostart: () => Promise<void>;
}) {
  const { t } = useApp();
  const [report, setReport] = useState<UnattendedStatus | null>(null);
  const [busy, setBusy] = useState("");
  const [error, setError] = useState("");
  const supported = useRef<boolean | null>(null);
  const prevAutostart = useRef<boolean | undefined>(autostartOn);

  const load = useCallback(async () => {
    if (supported.current === false) return;
    try {
      const value = await shellCall<unknown>("unattended_status");
      if (isUnattendedStatus(value)) {
        supported.current = true;
        setReport(value);
      } else {
        supported.current = false;
        setReport(null);
      }
    } catch {
      supported.current = false;
      setReport(null);
    }
  }, []);

  useEffect(() => {
    void load();
  }, [load]);

  useEffect(() => {
    const previous = prevAutostart.current;
    prevAutostart.current = autostartOn;
    if (previous !== undefined && previous !== autostartOn && supported.current === true) {
      void load();
    }
  }, [autostartOn, load]);

  useEffect(() => {
    const refresh = () => { if (!document.hidden && supported.current === true) void load(); };
    window.addEventListener("focus", refresh);
    document.addEventListener("visibilitychange", refresh);
    return () => {
      window.removeEventListener("focus", refresh);
      document.removeEventListener("visibilitychange", refresh);
    };
  }, [load]);

  if (!report) return null;

  const has = (action: string) => report.actions.includes(action);
  const runAction = async (action: string) => {
    setBusy(action);
    setError("");
    try {
      const next = await shellCall<unknown>("unattended_action", { action });
      if (isUnattendedStatus(next)) setReport(next);
      else await load();
    } catch (problem) {
      setError(problem instanceof Error ? problem.message : String(problem));
    } finally {
      setBusy("");
    }
  };

  const autologinCopy = (() => {
    const { platform, autologin } = report;
    const cur = autologin.current_user || t("当前账户", "your account");
    if (platform === "macos") {
      if (autologin.blocker === "filevault") {
        return t(
          "已开启 FileVault 全盘加密，macOS 会阻止自动登录。请先在「隐私与安全性 → FileVault」关闭加密，再到「用户与群组」开启自动登录。",
          "FileVault is enabled, which prevents macOS automatic login. Turn off FileVault in Privacy & Security, then enable automatic login in Users & Groups.",
        );
      }
      if (autologin.state === "ready") {
        return t(
          `已为账户 ${autologin.user || cur} 开启系统自动登录。`,
          `macOS automatic login is enabled for ${autologin.user || cur}.`,
        );
      }
      if (autologin.blocker === "other_user") {
        return t(
          `当前自动登录账户是 ${autologin.user}，不是当前用户 ${cur}；请在「系统设置 → 用户与群组」中切换为 ${cur}。`,
          `Automatic login is currently set to ${autologin.user} instead of ${cur}. Switch it to ${cur} in System Settings → Users & Groups.`,
        );
      }
      return t(
        "请在「系统设置 → 用户与群组 → 自动登录」中选择当前账户，重启后会自动进入桌面。",
        "Choose your account under System Settings → Users & Groups → Automatically log in so this Mac signs in after a reboot.",
      );
    }

    if (platform === "windows") {
      if (autologin.manager === "windows_service") {
        return t(
          "已由 CraniBox 系统服务托管：开机无需登录即可在线，远程桌面直接支持登录界面、锁屏、UAC 及无显示器自动虚拟屏（不依赖 RDP）。",
          "Managed by the CraniBox Windows Service: online at boot before sign-in, with login screen, lock screen, UAC, and automatic virtual display support (no RDP required).",
        );
      }
      if (autologin.state === "ready") {
        return t(
          `已为账户 ${autologin.user || cur} 启用 Windows 自动登录（AutoAdminLogon）。`,
          `Windows automatic sign-in (AutoAdminLogon) is enabled for ${autologin.user || cur}.`,
        );
      }
      if (autologin.blocker === "other_user") {
        return t(
          `当前自动登录账户是 ${autologin.user}，不是当前用户 ${cur}。请用微软官方 Sysinternals Autologon 改为 ${cur}。`,
          `Automatic sign-in is set to ${autologin.user} instead of ${cur}. Use Microsoft Sysinternals Autologon to switch it to ${cur}.`,
        );
      }
      if (autologin.blocker === "passwordless") {
        return t(
          "当前系统开启了 Windows Hello 无密码登录，netplwiz 可能隐藏自动登录勾选框。请使用微软官方 Sysinternals Autologon（凭据由 Windows LSA 加密保存）配置自动登录。",
          "Windows Hello passwordless sign-in hides the netplwiz checkbox. Use Microsoft Sysinternals Autologon (stores credentials encrypted in Windows LSA) to configure automatic sign-in.",
        );
      }
      return t(
        "推荐使用微软官方 Sysinternals Autologon（由 Windows LSA 加密保存凭据），或在 netplwiz 中取消「要使用本计算机，用户必须输入用户名和密码」。",
        "Use Microsoft Sysinternals Autologon (stores credentials encrypted in Windows LSA), or uncheck “Users must enter a user name and password” in netplwiz.",
      );
    }

    // Linux
    const dm = dmLabel(autologin.manager);
    if (autologin.state === "ready") {
      return t(
        `已在 ${dm} 中为账户 ${autologin.user || cur} 配置自动登录。`,
        `Automatic login is configured in ${dm} for ${autologin.user || cur}.`,
      );
    }
    if (autologin.blocker === "other_user") {
      return t(
        `${dm} 当前自动登录账户是 ${autologin.user}，不是当前用户 ${cur}。请改为 ${cur}。`,
        `${dm} is currently set to auto-login ${autologin.user} instead of ${cur}. Update it to ${cur}.`,
      );
    }
    if (autologin.manager === "sddm") {
      return t(
        "请在 KDE「系统设置 → 登录屏幕 (SDDM) → 行为」中开启自动登录，或在终端执行下方命令写入配置。",
        "Enable automatic login in KDE System Settings → Login Screen (SDDM) → Behavior, or run the command below.",
      );
    }
    if (autologin.manager === "gdm") {
      return t(
        "请在 GNOME「系统设置 → 系统 → 用户」中开启「自动登录」，或将下方配置加入 GDM 配置文件。",
        "Turn on Automatic Login in GNOME Settings → System → Users, or add the snippet below to GDM’s config.",
      );
    }
    if (autologin.manager === "lightdm") {
      return t(
        "请在 LightDM 配置中设置 autologin-user，或在终端运行下方命令。",
        "Configure autologin-user in LightDM, or run the command below.",
      );
    }
    return t(
      "未检测到常见的桌面显示管理器（SDDM / GDM / LightDM）。如为无桌面 Linux 服务器，可运行下方命令启用 systemd 用户常驻。",
      "No SDDM, GDM or LightDM display manager was detected. On headless Linux servers, enable systemd user lingering with the command below.",
    );
  })();

  const sleepCopy = (() => {
    const { platform, sleep } = report;
    if (sleep.state === "ready") {
      const extra = platform === "macos" && sleep.autorestart_after_power_loss === false
        ? t("如需断电来电后自动开机，可运行下方命令开启 autorestart。", "To boot automatically after power loss, run the command below.")
        : t("同时建议关闭超时自动锁屏，确保随时可以直连桌面。", "Also disable idle auto-lock so remote desktop stays reachable.");
      return t("接通电源时已设为永不休眠。", "Set to never sleep on AC power.") + " " + extra;
    }
    if (sleep.state === "action_needed") {
      const mins = sleep.minutes ?? 0;
      return t(
        `接通电源时将在 ${mins} 分钟后进入休眠，休眠后设备会离线。请设为「永不休眠」并关闭超时自动锁屏。`,
        `This device sleeps after ${mins} min on AC power, taking it offline. Set sleep to Never and disable idle auto-lock.`,
      );
    }
    return t(
      "未能自动读取休眠策略。请在系统电源设置中将接通电源设为「永不休眠」，并关闭超时自动锁屏。",
      "Could not read the sleep policy automatically. Set AC power sleep to Never and disable idle auto-lock in system settings.",
    );
  })();

  const showSleepCmd = !!report.commands.sleep && (
    report.sleep.state !== "ready" ||
    (report.platform === "macos" && report.sleep.autorestart_after_power_loss === false)
  );
  const showAutologinCmd = !!report.commands.autologin && report.autologin.state !== "ready";

  return <Card label={t("无人值守（重启自动上线）", "Unattended access (recover after reboot)")}>
    <div className="cx-card-head">
      <span className="cx-card-icon"><Power size={20} aria-hidden="true" /></span>
      <div className="cx-grow">
        <div className="cx-between">
          <h3>{t("无人值守（重启自动上线）", "Unattended access (recover after reboot)")}</h3>
          <div className="cx-actions">
            {report.ready
              ? <Pill tone="good" icon={Check}>{t("已就绪", "Ready")}</Pill>
              : report.autologin.state === "blocked"
                ? <Pill tone="bad" icon={ShieldAlert}>{t("存在阻止项", "Blocked")}</Pill>
                : <Pill tone="warn" icon={CircleAlert}>{t("待配置", "Needs setup")}</Pill>}
            <button type="button" className="cx-btn small ghost" disabled={!!busy} onClick={() => void load()}>
              <RefreshCw size={14} aria-hidden="true" />{t("重新检测", "Check again")}
            </button>
          </div>
        </div>
        <p className="cx-muted cx-small">
          {t(
            "配合系统自动登录，重启后无需人工输入密码，桌面、终端和 Agent 会自动恢复在线。",
            "With OS automatic sign-in, desktop, terminal and agents come back online automatically after a reboot.",
          )}
        </p>
      </div>
    </div>

    {error && <div style={{ marginTop: 12 }}><Alert>{error}</Alert></div>}

    <div className="cx-perm-list" style={{ marginTop: 14 }}>
      {/* 1. CraniBox autostart */}
      <div className={"cx-perm-row cx-unattended-row" + (report.autostart.state !== "ready" ? " missing" : "")}>
        <div className="cx-grow">
          <div className="cx-between">
            <strong>{t("1. CraniBox 登录自启", "1. Start CraniBox at login")}</strong>
            {statePill(report.autostart.state, t)}
          </div>
          <small>
            {report.autostart.state === "ready"
              ? (report.autologin.manager === "windows_service"
                ? t("已由 CraniBox Windows 系统服务开机自启，并在异常退出时自动重启。", "Started automatically at boot by the CraniBox Windows Service with automatic crash recovery.")
                : report.autostart.recovery_task
                  ? t("已开启，且已启用 Windows 任务计划自动恢复（异常退出自动拉起）。", "Enabled with Windows Task Scheduler recovery.")
                  : t("已开启，进入桌面后 CraniBox 会在后台自动启动。", "Enabled. CraniBox starts automatically in the background after sign-in."))
              : t("请先开启登录时自动启动，否则自动登录桌面后 CraniBox 不会运行。", "Enable start at login so CraniBox launches automatically after sign-in.")}
          </small>
          <div className="cx-actions" style={{ marginTop: 8 }}>
            {report.autostart.state !== "ready" && (
              <button type="button" className="cx-btn small primary" disabled={!!busy} onClick={() => void (async () => {
                setBusy("autostart"); setError("");
                try { await onEnableAutostart(); await load(); }
                catch (problem) { setError(problem instanceof Error ? problem.message : String(problem)); }
                finally { setBusy(""); }
              })()}>
                {t("立即开启", "Enable now")}
              </button>
            )}
            {has("configure_recovery") && (
              <button type="button" className="cx-btn small" disabled={!!busy} onClick={() => void runAction("configure_recovery")}>
                {report.autostart.recovery_task ? t("管理自动恢复任务…", "Manage recovery task…") : t("启用登录后自动恢复…", "Enable session recovery…")}
              </button>
            )}
          </div>
        </div>
      </div>

      {/* 2. OS automatic login */}
      <div className={"cx-perm-row cx-unattended-row" + (report.autologin.state !== "ready" ? " missing" : "")}>
        <div className="cx-grow">
          <div className="cx-between">
            <strong>{t("2. 操作系统自动登录", "2. OS automatic sign-in")}</strong>
            {statePill(report.autologin.state, t)}
          </div>
          <small>{autologinCopy}</small>
          <div className="cx-actions" style={{ marginTop: 8 }}>
            {has("open_filevault_settings") && (
              <button type="button" className="cx-btn small primary" disabled={!!busy} onClick={() => void runAction("open_filevault_settings")}>
                <ExternalLink size={13} aria-hidden="true" />{t("打开 FileVault 设置", "Open FileVault settings")}
              </button>
            )}
            {has("open_autologon_download") && (
              <button type="button" className={"cx-btn small" + (report.autologin.state !== "ready" ? " primary" : "")} disabled={!!busy} onClick={() => void runAction("open_autologon_download")}>
                <ExternalLink size={13} aria-hidden="true" />{t("打开微软 Autologon 页面", "Open Microsoft Autologon")}
              </button>
            )}
            {has("open_autologin_settings") && (
              <button type="button" className={"cx-btn small" + (report.autologin.state !== "ready" && !has("open_filevault_settings") && !has("open_autologon_download") ? " primary" : "")} disabled={!!busy} onClick={() => void runAction("open_autologin_settings")}>
                <ExternalLink size={13} aria-hidden="true" />{report.platform === "windows" ? t("打开 netplwiz", "Open netplwiz") : t("打开自动登录设置", "Open login settings")}
              </button>
            )}
          </div>
          {showAutologinCmd && report.commands.autologin && (
            <CopyCommand command={report.commands.autologin} label={t("自动登录配置命令", "Automatic login command")} t={t} />
          )}
        </div>
      </div>

      {/* 3. Prevent sleep & auto-lock */}
      <div className={"cx-perm-row cx-unattended-row" + (report.sleep.state === "action_needed" ? " missing" : "")}>
        <div className="cx-grow">
          <div className="cx-between">
            <strong>{t("3. 防止休眠与自动锁屏", "3. Prevent sleep & auto-lock")}</strong>
            {statePill(report.sleep.state, t)}
          </div>
          <small>{sleepCopy}</small>
          <div className="cx-actions" style={{ marginTop: 8 }}>
            {has("open_sleep_settings") && (
              <button type="button" className={"cx-btn small" + (report.sleep.state === "action_needed" ? " primary" : "")} disabled={!!busy} onClick={() => void runAction("open_sleep_settings")}>
                <ExternalLink size={13} aria-hidden="true" />{t("打开电源设置", "Open power settings")}
              </button>
            )}
            {has("open_lock_settings") && (
              <button type="button" className="cx-btn small" disabled={!!busy} onClick={() => void runAction("open_lock_settings")}>
                <ExternalLink size={13} aria-hidden="true" />{t("打开锁屏设置", "Open lock screen settings")}
              </button>
            )}
          </div>
          {showSleepCmd && report.commands.sleep && (
            <CopyCommand command={report.commands.sleep} label={t("防休眠命令", "Prevent sleep command")} t={t} />
          )}
        </div>
      </div>
    </div>

    <p className="cx-muted cx-small" style={{ marginTop: 12 }}>
      {t(
        "仅建议在可信的物理环境或私有虚拟机中开启自动登录。CraniBox 仅检测状态并打开系统设置，不读取或保存你的系统登录密码。",
        "Only enable automatic sign-in in trusted physical environments or private VMs. CraniBox only checks status and opens OS settings — it never reads or stores your OS password.",
      )}
    </p>
  </Card>;
}
