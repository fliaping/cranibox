import { useCallback, useEffect, useRef, useState } from 'react';
import { ExternalLink, Maximize, Monitor, RefreshCw, Unplug } from 'lucide-react';
import { DesktopButton } from '../app/DesktopButton';
import { request } from '../workspace';
import type { DesktopTarget } from './transport';
import { inAndroidApp } from '../app/shell';
import { RequesterStatus } from '../access/Access';

type Page = { url: string; protocol: 'tailremote' | 'selkies' | string };
/** The shared desktop's own web interface: TailRemote or Selkies as served by the target.
 * The node forwards it on a separate origin, so it never sees this console. */
export function DesktopViewer({ target, language = 'en', openExternal, onPopOut }: { onPopOut?: () => void; target: DesktopTarget; language?: string; openExternal?: (url: string) => Promise<unknown> }) {
  const t = (cn: string, en: string) => language.startsWith('zh') ? cn : en;
  const shell = useRef<HTMLDivElement>(null);
  const controller = useRef<AbortController | null>(null);
  const [page, setPage] = useState<Page | null>(null), [phase, setPhase] = useState<'connecting' | 'connected' | 'browser' | 'closed'>('connecting');
  const [error, setError] = useState(''), [attempt, setAttempt] = useState(0), [busy, setBusy] = useState(false);
  const issue = useCallback(() => request('/api/desktop/page', { node: target.node, local: target.local }, { signal: controller.current?.signal }) as Promise<Page>, [target.node, target.local]);
  useEffect(() => {
    let gone = false;
    controller.current = new AbortController();
    setPhase('connecting'); setError(''); setPage(null);
    issue().then(value => { if (!gone) { setPage(value); setPhase('connected'); } })
      .catch(e => { if (!gone) { setError(e instanceof DOMException && e.name === 'AbortError' ? '' : e instanceof Error ? e.message : String(e)); setPhase('closed'); } });
    return () => { gone = true; controller.current?.abort(); };
  }, [issue, attempt]);
  function disconnect() { controller.current?.abort(); setPage(null); setPhase('closed'); setError(''); }
  async function fullscreen() {
    try {
      if (document.fullscreenElement) await document.exitFullscreen();
      else if (shell.current?.requestFullscreen) await shell.current.requestFullscreen();
      else throw Error('Fullscreen unavailable');
    } catch { setError(t('当前浏览器不支持全屏，请使用“在浏览器打开”。', 'Fullscreen is unavailable here. Use Open in browser instead.')); }
  }
  async function openInBrowser() {
    // A fresh one-time link: the browser keeps its own session. Close the embedded
    // page first, since a desktop accepts one controller at a time.
    setBusy(true); setError(''); setPage(null);
    controller.current?.abort(); controller.current = new AbortController();
    const tab = openExternal ? null : window.open('about:blank', '_blank');
    try {
      let value: Page | undefined, failure: unknown;
      for (let tries = 0; tries < 6 && !value; tries++) {
        if (tries) await new Promise(resolve => setTimeout(resolve, 500));
        try { value = await issue(); } catch (e) { if (e instanceof DOMException && e.name === 'AbortError') throw e; failure = e; }
      }
      if (!value) throw failure;
      if (openExternal) await openExternal(value.url);
      else if (tab) { tab.opener = null; tab.location.replace(value.url); }
      else throw Error(t('浏览器阻止了新窗口，请允许弹出窗口后重试。', 'The browser blocked the new window. Allow pop-ups and retry.'));
      setPhase('browser');
    } catch (e) { tab?.close(); setError(e instanceof Error ? e.message : String(e)); setPhase('closed'); }
    finally { setBusy(false); }
  }
  const status = phase === 'connected' ? t('已连接', 'Connected') : phase === 'connecting' ? t('正在连接…', 'Connecting…') : phase === 'browser' ? t('已在浏览器中打开', 'Opened in browser') : t('已断开', 'Disconnected');
  return <div className="vnc-viewer" ref={shell}>
    <div className="vnc-toolbar"><div className="vnc-title"><p role="status"><span className={'vnc-dot ' + phase} />{status}</p>{page && page.protocol !== 'unknown' && <small className="vnc-protocol">{page.protocol === 'selkies' ? 'Selkies' : 'TailRemote'}</small>}</div><div className="direct-actions">
      {onPopOut && <DesktopButton node={target.node} variant="window" disabled={busy || phase === 'connecting'} onWindow={onPopOut} onBrowser={openInBrowser} />}
      <button disabled={phase !== 'connected'} aria-label={t('全屏桌面', 'Fullscreen desktop')} title={t('全屏', 'Fullscreen')} onClick={() => void fullscreen()}><Maximize size={16} aria-hidden="true" /></button>
      {!onPopOut && !inAndroidApp() && <button disabled={busy || phase === 'connecting'} onClick={() => void openInBrowser()}><ExternalLink size={16} aria-hidden="true" />{t('在浏览器打开', 'Open in browser')}</button>}
      {phase === 'connected' || phase === 'connecting' ? <button disabled={busy} onClick={disconnect}><Unplug size={16} aria-hidden="true" />{t('断开', 'Disconnect')}</button> : <button disabled={busy} onClick={() => setAttempt(value => value + 1)}><RefreshCw size={16} aria-hidden="true" />{phase === 'browser' ? t('在此显示', 'Show here') : t('重新连接', 'Reconnect')}</button>}
    </div></div>
    {error && <p className="direct-error" role="alert">{error}</p>}
    <RequesterStatus target={target.node} />
    {page ? <iframe className="vnc-screen vnc-frame" src={page.url} title={t('远程桌面画面', 'Remote desktop display')} allow="fullscreen; clipboard-read; clipboard-write; autoplay; microphone; camera; gamepad; keyboard-map" />
      : <div className="vnc-placeholder"><Monitor size={36} aria-hidden="true" /><p>{phase === 'connecting' ? t('正在建立桌面连接', 'Opening desktop connection') : phase === 'browser' ? t('桌面已在浏览器中打开。需要时可在此重新显示。', 'The desktop is open in your browser. Show it here again any time.') : t('桌面仍在目标设备运行', 'The desktop keeps running on the target')}</p></div>}
    <p className="vnc-footnote cx-sr">{t('显示的是目标桌面服务自己的界面（TailRemote 或 Selkies），经端到端加密通道原样转发。关闭查看器不会注销目标桌面。', 'This is the desktop server’s own interface (TailRemote or Selkies), forwarded over the end-to-end encrypted tunnel. Closing the viewer keeps the target desktop running.')}</p>
  </div>;
}
