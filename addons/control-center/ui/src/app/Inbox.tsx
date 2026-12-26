import { CircleCheck } from "lucide-react";
import { useApp } from "./store";
import { ApprovalCard, Empty } from "./ui";

export function Approvals() {
  const { t, api, approvals, busy, run, deviceName } = useApp();
  return <>
    {approvals.length ? <div className="cx-stack">{approvals.map(card => <ApprovalCard key={card.id} card={card} t={t} busy={busy} deviceName={deviceName}
      onDecide={decision => void run(() => api.call("POST", "/approvals/" + encodeURIComponent(card.id), { decision }))} />)}</div>
      : <Empty icon={CircleCheck} title={t("都处理好了", "You’re all caught up")}>{t("配对新设备、Agent 使用工具、操作屏幕等需要你决定的事，会出现在这里。", "Pairing a new device, an agent using a tool or controlling a screen: anything that needs your decision appears here.")}</Empty>}
  </>;
}
