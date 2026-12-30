import { useCallback } from "react";
import { request } from "../workspace";
import { inAndroidApp, inShell, shellCall } from "./shell";
import { useApp } from "./store";

const opening = new Set<string>();

/** Leave the current console mounted. Only the desktop service gets a new window. */
export function useOpenDesktop() {
  const { t, setNotice, devices } = useApp();
  return useCallback(async (node: string, mode: "window" | "browser" = "window") => {
    if (inAndroidApp()) {
      const target = devices.find(item => item.node_id === node);
      const name = target?.name?.trim() || "";
      const query = "node=" + encodeURIComponent(node) + (name ? "&name=" + encodeURIComponent(name) : "");
      window.location.href = "/__cranibox/android/desktop?" + query;
      return;
    }
    if (opening.has(node)) return;
    opening.add(node);
    let popup: Window | null = null;
    try {
      const target = { node, local: false };
      if (inShell() && mode === "window") {
        await request("/api/desktop/page", { ...target, window: true });
        return;
      }
      // Reserve the tab during the click, before waiting for the one-time gateway URL.
      if (!inShell()) {
        popup = window.open("about:blank", "_blank", mode === "window" ? "popup,width=1280,height=800" : undefined);
        if (!popup) throw Error(t("请允许弹出窗口后重试。", "Allow pop-ups and retry."));
        popup.opener = null;
      }
      const page = await request("/api/desktop/page", target) as { url: string };
      if (!popup) await shellCall("open_external", { url: page.url });
      else if (!popup.closed) popup.location.replace(page.url);
    } catch (error) {
      popup?.close();
      setNotice(error instanceof Error ? error.message : String(error));
    } finally {
      opening.delete(node);
    }
  }, [t, setNotice, devices]);
}
