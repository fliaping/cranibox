import { CircleCheck } from "lucide-react";
import { RemotePendingCards, useRemote } from "../access/Remote";
import { useApp } from "./store";
import { ApprovalCard, Empty } from "./ui";

export function Approvals() {
  const { t, api, approvals, busy, run, deviceName } = useApp();
  const { view } = useRemote();
  const remoteCount = (view?.devices || []).reduce((sum, device) => sum + device.requests.length, 0);
  const total = approvals.length + remoteCount;
  return <>
    {total ? <div className="cx-stack">
      {approvals.map(card => <ApprovalCard key={card.id} card={card} t={t} busy={busy} deviceName={deviceName}
        onDecide={decision => void run(() => api.call("POST", "/approvals/" + encodeURIComponent(card.id), { decision }))} />)}
      <RemotePendingCards />
    </div>
      : <Empty icon={CircleCheck} title={t("都处理好了", "You’re all caught up")}>{t("配对新设备、Agent 使用高风险工具或操控屏幕等需要你审批的事，会汇总在这里；你可以在任意一台己方设备上直接批准。", "Pairing a new device, an agent running risky tools or controlling a screen: requests across your devices appear here so you can approve from any of them.")}</Empty>}
  </>;
}
