import { CircleStop, Globe, RefreshCw } from 'lucide-react';
import { useEffect, useRef, useState } from 'react';
import type { DirectClient } from './DirectDevicesView';
import { RequesterStatus } from '../access/Access';

export function BrowserTargetPanel({ client, node, language, showCommand = true }: { client: DirectClient; node: string; language: string; showCommand?: boolean }) {
  const t = (cn: string, en: string) => language.startsWith('zh') ? cn : en;
  const [busy, setBusy] = useState(false), [stopping, setStopping] = useState(false), [error, setError] = useState('');
  const [status, setStatus] = useState<{ paused: boolean; backend_available?: boolean; control_busy?: boolean }>();
  const serial = useRef(0), mounted = useRef(true);
  useEffect(() => { mounted.current = true; return () => { mounted.current = false; ++serial.current; }; }, []);
  async function call(operation: 'status' | 'emergency_stop') {
    const current = ++serial.current; setError('');
    if (operation === 'status') setBusy(true); else setStopping(true);
    try {
      const value = await client({ operation: 'browser', node, command: { operation } }) as { node: string; result: typeof status };
      if (value.node !== node) throw Error(t('响应设备身份不匹配。', 'Response device identity does not match.'));
      if (mounted.current && current === serial.current) setStatus(value.result);
    } catch (error) { if (mounted.current && current === serial.current) setError(error instanceof Error ? error.message : String(error)); }
    finally { if (mounted.current) { if (operation === 'status') setBusy(false); else setStopping(false); } }
  }
  return <section className="cx-stack" aria-label={t('目标浏览器', 'Target browser')}>
    <div className="cx-card-head">
      <span className="cx-card-icon"><Globe size={20} aria-hidden="true" /></span>
      <div className="cx-grow">
        <h3>{t('目标浏览器', 'Target browser')}</h3>
        {showCommand && <p className="cx-muted">{t('在调用设备上运行下方 MCP 命令，让 Agent 通过已保存的直连凭据操作浏览器。', 'Run this MCP command on the calling device to use its saved browser connection.')}</p>}
      </div>
    </div>
    {showCommand && <code className="browser-command">cranibox peer call --node {node} browser-mcp</code>}
    <p role="status" className="cx-muted">{status ? status.paused ? t('已停止，请在目标设备恢复。', 'Stopped. Resume on the target device.') : !status.backend_available ? t('目标浏览器不可用。', 'Target browser unavailable.') : status.control_busy ? t('浏览器正在被远程控制。', 'Browser has a remote controller.') : t('目标浏览器就绪。', 'Target browser ready.') : t('尚未检查目标浏览器。', 'Target browser not checked.')}</p>
    <div className="cx-actions">
      <button className="cx-btn" disabled={busy || stopping} onClick={() => void call('status')}><RefreshCw size={16} aria-hidden="true" />{busy ? t('检查中…', 'Checking…') : t('检查目标浏览器', 'Check target browser')}</button>
      <button className="cx-btn danger" disabled={stopping} onClick={() => void call('emergency_stop')}><CircleStop size={16} aria-hidden="true" />{stopping ? t('正在停止…', 'Stopping…') : t('停止目标浏览器操作', 'Stop target browser control')}</button>
    </div>
    {error && <p role="alert" className="direct-error">{error}</p>}
    <RequesterStatus target={node} />
  </section>;
}
