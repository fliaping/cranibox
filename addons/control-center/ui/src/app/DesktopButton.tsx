import { AppWindow, ChevronDown, Globe, Monitor, MonitorUp } from "lucide-react";
import { TerminalMenu as ActionMenu } from "../terminal/TerminalMenu";
import { canExtendToDevice, openExtendScreen } from "./ExtendScreen";
import { inAndroidApp } from "./shell";
import { useApp } from "./store";
import { useOpenDesktop } from "./useOpenDesktop";

type Props = {
  node: string;
  variant?: "detail" | "small" | "icon" | "window";
  disabled?: boolean;
  onWindow?: () => void;
  onBrowser?: () => void;
};

/** The embedded viewer releases its session before handing off to another window. */
export function DesktopButton({ node, variant = "detail", disabled, onWindow, onBrowser }: Props) {
  const { t, devices } = useApp();
  const targetDevice = devices.find(item => item.node_id === node);
  const canExtend = targetDevice ? canExtendToDevice(targetDevice) : false;
  const openDesktop = useOpenDesktop();
  const openWindow = onWindow ?? (() => openDesktop(node));
  const openBrowser = onBrowser ?? (() => openDesktop(node, "browser"));
  const windowLabel = t("新窗口打开", "Open in new window");
  const labels = {
    detail: t("远程桌面", "Remote desktop"),
    small: t("桌面", "Desktop"),
    icon: t("远程桌面", "Remote desktop"),
    window: windowLabel,
  };
  const label = labels[variant];
  const Icon = variant === "window" ? AppWindow : Monitor;
  const android = inAndroidApp();
  const style = { detail: "cx-btn", small: "cx-btn small", icon: "cx-icon-btn", window: "cx-btn primary" };
  const main = <button type="button" className={style[variant]} disabled={disabled} onClick={openWindow}
    aria-label={label} title={android || variant === "window" ? label : label + " · " + windowLabel}>
    <Icon size={variant === "small" ? 15 : 16} aria-hidden="true" />{variant !== "icon" && label}
  </button>;
  if (android) return main;
  return <div className={"cx-desktop-split " + variant}>
    {main}
    <ActionMenu icon={ChevronDown} disabled={disabled} label={t("选择桌面打开方式", "Desktop opening options")}>
      <button type="button" role="menuitem" disabled={disabled} onClick={openWindow}>
        <AppWindow size={16} aria-hidden="true" />{windowLabel}
      </button>
      <button type="button" role="menuitem" disabled={disabled} onClick={openBrowser}>
        <Globe size={16} aria-hidden="true" />{t("在浏览器中打开", "Open in browser")}
      </button>
      {canExtend && <button type="button" role="menuitem" disabled={disabled} onClick={() => openExtendScreen(node)}>
        <MonitorUp size={16} aria-hidden="true" />{t("将本机屏幕扩展到此设备", "Extend this screen here")}
      </button>}
    </ActionMenu>
  </div>;
}
