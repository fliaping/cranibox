import { request, type FullConfig } from '@playwright/test';
import { spawn } from 'node:child_process';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';
import { fileURLToPath } from 'node:url';

// Sign into a disposable mock node. Never read the active desktop's endpoint or preferences.
export default async function setup(config: FullConfig) {
  const url = new URL(config.projects[0].use.baseURL!);
  const home = await mkdtemp(path.join(tmpdir(), 'cb-test-'));
  const binary = process.env.CRANIBOX_BIN || fileURLToPath(new URL('../../../../target/debug/cranibox', import.meta.url));
  const node = spawn(binary, ['--config', path.join(home, 'settings.json'), 'serve', '--listen', url.host], {
    env: { ...process.env, HOME: home, USERPROFILE: home, CRANIBOX_APP_MOCK: '1', CRANIBOX_NO_MANAGED: '1' },
    stdio: 'ignore',
  });
  const stopped = new Promise<void>(resolve => node.once('close', () => resolve()));
  let startupError: Error | undefined;
  node.on('error', error => { startupError = error; });
  async function cleanup() {
    if (node.pid && node.exitCode === null) node.kill();
    await stopped;
    await rm(home, { recursive: true, force: true });
  }
  try {
    for (let i = 0; i < 100; i++) {
      if (startupError) throw startupError;
      if (node.exitCode !== null) throw Error('Mock node exited. Check CRANIBOX_BIN and port ' + url.port);
      const raw = await readFile(path.join(home, 'ui.endpoint.json'), 'utf8').catch(() => '');
      if (!raw) { await delay(100); continue; }
      const { token, address } = JSON.parse(raw);
      if (!token || address !== url.host) throw Error('Unexpected mock endpoint');
      const client = await request.newContext();
      try {
        const response = await client.get(url.href, { params: { token } });
        if (!response.ok()) throw Error('Mock sign-in failed');
        const state = path.join(home, 'state.json');
        await client.storageState({ path: state });
        process.env.CRANIBOX_STUDIO_STATE = state;
        return cleanup;
      } finally { await client.dispose(); }
    }
    throw Error('Mock node failed to start');
  } catch (e) {
    await cleanup();
    throw e;
  }
}
