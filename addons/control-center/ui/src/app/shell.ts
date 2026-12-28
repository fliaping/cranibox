import { signInAgain } from '../access/request';
/** Native operations offered only by the desktop app (window.workspaceWeb.shell). */
export type ShellStatus = { autostart: boolean; version: string; platform: string };
/** The app is also the `cranibox` command; `command` is the one PATH finds. */
export type CommandLine = { program: string; command?: string | null; ready: boolean; installable: boolean };
export type UnattendedCheckState = 'ready' | 'action_needed' | 'blocked' | 'unknown';
export type UnattendedStatus = {
  platform: string;
  ready: boolean;
  autostart: { state: UnattendedCheckState; recovery_task?: boolean };
  autologin: {
    state: UnattendedCheckState;
    user?: string;
    current_user?: string;
    blocker?: string;
    manager?: string;
    session?: string;
  };
  sleep: {
    state: UnattendedCheckState;
    minutes?: number;
    autorestart_after_power_loss?: boolean;
  };
  actions: string[];
  commands: { autologin?: string; sleep?: string };
};
export const inAndroidApp = () => navigator.userAgent.includes("CraniBoxAndroid/");
export const inShell = () => window.workspaceWeb?.shell === true;
export async function shellCall<T = unknown>(operation: string, body: Record<string, unknown> = {}): Promise<T> {
  const response = await fetch('/api/shell', { method: 'POST', credentials: 'same-origin', headers: { 'content-type': 'application/json', 'x-workspace-csrf': window.workspaceWeb.csrf }, body: JSON.stringify({ operation, ...body }) });
  signInAgain(response);
  const value = await response.json().catch(() => ({}));
  if (!response.ok) throw Error(value.message || value.error || 'Request failed (' + response.status + ')');
  return value as T;
}
