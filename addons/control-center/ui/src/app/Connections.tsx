import { Languages, Moon, Sun, SunMoon, Palette, ShieldCheck, WandSparkles } from "lucide-react";
import { Link } from "react-router-dom";
import { DesktopAppSettings } from "./DesktopAppSettings";
import { inShell } from "./shell";
import { stored, useApp, type Theme } from "./store";
import { useState } from "react";
import { DeviceIcon } from "./DeviceIcon";
import { isThis } from "./ui";
import { UpdatePanel } from "./UpdatePanel";

function DeviceUpdates() {
  const { devices, t } = useApp();
  const [node, setNode] = useState("self");
  const targets = devices.filter(d => isThis(d) || d.same_identity || d.caps.update === true);
  const active = targets.find(d => node === "self" ? isThis(d) : d.node_id === node);
  return <div className="cx-stack">
    {targets.length > 1 && <div className="cx-actions" role="group" aria-label={t("更新设备", "Update device")}>
      {targets.map(d => {
        const id = isThis(d) ? "self" : d.node_id;
        const offline = id !== "self" && !d.online;
        return <button type="button" key={id} className={"cx-btn small" + (id === node ? " primary" : "")} aria-pressed={id === node}
          disabled={offline} onClick={() => setNode(id)}><DeviceIcon device={d} size={15} />{d.name}
          {id === "self" ? t(" · 本机", " · This device") : offline ? t(" · 离线", " · Offline") : ""}</button>;
      })}
    </div>}
    {node === "self" || active ? <UpdatePanel node={node} /> : <button className="cx-btn" onClick={() => setNode("self")}>{t("返回本机更新", "Back to this device")}</button>}
  </div>;
}

export function Settings() {
  const { t, theme, setTheme, setLocale } = useApp();
  const themes: [Theme, string, typeof Sun][] = [["system", t("跟随系统", "System"), SunMoon], ["light", t("浅色", "Light"), Sun], ["dark", t("深色", "Dark"), Moon]];
  return <div className="cx-stack loose">
    {inShell() && <DesktopAppSettings section="app" />}
    <DeviceUpdates />
    <div className="cx-grouped-list cx-preferences">
      <section className="cx-grouped-row" aria-label={t("外观", "Appearance")}><div><h3><Palette size={16} aria-hidden="true" /> {t("外观", "Appearance")}</h3><p className="cx-muted cx-small">{t("浅色、深色，或跟随系统。", "Light, dark, or follow your system.")}</p></div>
        <div className="cx-segment" role="group" aria-label={t("外观", "Appearance")}>{themes.map(([value, label, Icon]) => <button key={value} aria-pressed={theme === value} onClick={() => setTheme(value)}><Icon size={15} aria-hidden="true" /> {label}</button>)}</div></section>
      <section className="cx-grouped-row" aria-label={t("语言", "Language")}><div><h3><Languages size={16} aria-hidden="true" /> {t("语言", "Language")}</h3><p className="cx-muted cx-small">{t("所有页面与系统托盘都会切换。", "Applies to every page and the system tray.")}</p></div>
        <label><span className="cx-sr">{t("语言", "Language")}</span><select className="cx-select" aria-label={t("语言", "Language")} value={window.workspaceWeb?.preferences?.language ?? stored("cranibox.language", "system")} onChange={event => setLocale(event.target.value)}><option value="system">{t("跟随系统", "System")}</option><option value="zh-cn">简体中文</option><option value="en">English</option></select></label></section>
      <section className="cx-grouped-row" aria-label={t("设置向导", "Setup guide")}><div><h3><WandSparkles size={16} aria-hidden="true" /> {t("设置向导", "Setup guide")}</h3><p className="cx-muted cx-small">{t("重新检查这台设备的权限、身份与恢复码。", "Check this device's permissions, identity and recovery code again.")}</p></div>
        <Link className="cx-btn" to="/app/setup">{t("打开向导", "Open setup guide")}</Link></section>
      <section className="cx-grouped-row" aria-label={t("隐私", "Privacy")}><div><h3><ShieldCheck size={16} aria-hidden="true" /> {t("隐私", "Privacy")}</h3><p className="cx-muted cx-small">{t("设备之间的流量端到端加密，经对等连接直接传输。没有中心服务器保存你的数据；需要你决定的操作都会出现在「待办」。", "Traffic between your devices is end-to-end encrypted and travels over direct peer connections. No central server keeps your data; anything that needs your decision appears in your Inbox.")}</p></div></section>
    </div>
  </div>;
}
