import { useCallback } from "react";
import { request } from "../workspace";
import { inShell } from "./shell";
import { useApp } from "./store";

const opening = new Set<string>();

/** Leave the current console mounted. Only the desktop service gets a new window. */
export function useOpenDesktop() {
  const { t, setNotice } = useApp();
  return useCallback(async (node: string) => {
    if (opening.has(node)) return;
    opening.add(node);
    let popup: Window | null = null;
    try {
      const target = { node, local: false };
      if (inShell()) {
        await request("/api/desktop/page", { ...target, window: true });
      } else {
        // Use the click gesture before waiting for the one-time gateway URL.
        popup = window.open("about:blank", "_blank", "popup,width=1280,height=800");
        if (!popup) throw Error(t("请允许弹出窗口，或在设备详情中选择「在此显示」。", "Allow pop-ups or select Show here in device details."));
        popup.opener = null;
        const page = await request("/api/desktop/page", target) as { url: string };
        if (!popup.closed) popup.location.replace(page.url);
      }
    } catch (error) {
      popup?.close();
      setNotice(error instanceof Error ? error.message : String(error));
    } finally {
      opening.delete(node);
    }
  }, [t, setNotice]);
}
