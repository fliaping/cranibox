import { test, expect, type Page } from '@playwright/test';
import type { NodeUpdate, UpdateRequest, UpdateStatus } from '../src/types';

const remote = 'node-0a1b2c3d4e5f60718293a4b5c6d7e8f9';
const available = { latest: '1.2.0', next: '1.3.0-rc.1', dev: '1.2.1-dev.7' };
function update(phase: UpdateStatus['phase'] = 'resolving'): UpdateStatus {
  return { id: 'update-1', spec: 'latest', phase, from: '1.1.0', to: '1.2.0', error: null, downloaded: 25, total: 100, started_at: 1792843200, updated_at: 1792843200 };
}
async function mock(page: Page, node = 'self', managed = true) {
  await page.route('**/api/v1/app/access', route => route.fulfill({ json: { peers: [], pending: [], approvals: [], sessions: [] } }));
  const model = {
    data: { node: node === 'self' ? 'local-device' : node, self: node === 'self', version: '1.1.0', runtime: { managed, state: managed ? 'confirmed' : null, version: managed ? '1.1.0' : null, os: 'linux', arch: 'x86_64', can_update: managed, reasons: managed ? [] : ['Unmanaged runtime'] }, status: null } as NodeUpdate,
    commands: [] as UpdateRequest[], queries: [] as string[], statusReads: 0, overallReads: 0,
    offline: false, missing: false, postError: '', availableError: '', available: { ...available },
  };
  await page.route('**/api/v1/app/update**', async route => {
    const request = route.request(), url = new URL(request.url());
    if (request.method() === 'POST') {
      const body = request.postDataJSON() as UpdateRequest;
      model.commands.push(body);
      expect(body.node).toBe(node);
      expect(request.headers()['x-workspace-csrf']).toBeTruthy();
      if (model.postError) return route.fulfill({ status: 409, json: { code: 'conflict', message: model.postError, status: 409 } });
      if (body.action === 'adopt') return route.fulfill({ json: { adopted: '1.1.0', needs_restart: true } });
      model.data.status = update(body.action === 'rollback' ? 'rolled_back' : 'resolving');
      if (body.action === 'rollback') Object.assign(model.data.status, { spec: 'rollback', to: '1.0.0' });
      else { model.data.status.spec = body.spec; model.data.status.to = available[body.spec as keyof typeof available] || body.spec; model.data.status.full = body.full; }
      return route.fulfill({ status: body.action === 'apply' ? 202 : 200, json: body.action === 'apply' ? { id: 'update-1' } : model.data.status });
    }
    expect(url.searchParams.get('node')).toBe(node);
    const individual = url.pathname.endsWith('/update-1');
    if (individual) model.statusReads++; else model.overallReads++;
    model.queries.push(url.search);
    if (model.offline) return route.fulfill({ status: 502, json: { code: 'remote_error', message: 'Device is unreachable or refused the request', status: 502 } });
    if (individual) return route.fulfill({ status: model.missing ? 404 : 200, json: model.missing ? { code: 'not_found', message: 'Update not found', status: 404 } : model.data.status });
    return route.fulfill({ json: { ...model.data, ...(url.searchParams.get('check') === '1' ? { available: model.available, available_error: model.availableError || null } : {}) } });
  });
  return model;
}
async function open(page: Page, node = 'self', zh = false) {
  await page.addInitScript(() => localStorage.setItem('cranibox.onboarded', '1'));
  await page.clock.install({ time: new Date('2026-10-24T12:00:00Z') });
  await page.clock.pauseAt(new Date('2026-10-24T12:00:01Z'));
  if (zh) await page.addInitScript(() => { localStorage.setItem('cranibox.language', 'zh-cn'); });
  await page.goto('/' + '#' + (node === 'self' ? '/app/settings' : '/app/device/' + node));
  const panel = page.getByRole('region', { name: zh ? '更新' : 'Updates', exact: true });
  await expect(panel).toBeVisible();
  return panel;
}

test('an explicitly managed shared host offers online updates and leaves approval to its owner', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.delegated = true;
  let enabled = true;
  await page.route('**/api/v1/app/devices', route => route.fulfill({ json: [
    { node_id: remote, name: 'Shared host', online: true, relation: 'host', same_identity: false,
      badges: [], kind: 'server', path: 'direct', caps: { desktop: true, update: enabled } },
  ] }));
  const panel = await open(page, remote);
  await expect(panel).toContainText('Its owner approves each installation');
  await expect(panel.getByRole('button', { name: 'Roll back' })).toHaveCount(0);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0' }).click();
  expect(model.commands).toEqual([{ node: remote, action: 'apply', spec: '1.2.0' }]);
  await expect(panel).toContainText('Resolving version…');
  enabled = false;
  await page.reload();
  await expect(page.locator('main h1').first()).toBeVisible();
  await expect(panel).toHaveCount(0);
});

test('self managed: channels, progress, restart failures and confirmed target version', async ({ page }) => {
  const model = await mock(page), panel = await open(page);
  await expect(panel).toContainText('1.1.0');
  await expect(panel).toContainText('linux / x86_64');
  await expect(panel).toContainText('Confirmed');
  expect(model.queries).toEqual(['?node=self']);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel.getByLabel('Update channel')).toHaveText(/Stable · 1.2.0.*Development · 1.2.1-dev.7.*Preview · 1.3.0-rc.1/);
  expect(model.queries.at(-1)).toBe('?node=self&check=1');
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  await expect(panel).toContainText('Resolving version…');
  expect(model.commands).toEqual([{ node: 'self', action: 'apply', spec: '1.2.0' }]);
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeDisabled();
  model.data.status!.phase = 'downloading';
  await page.clock.runFor(2000);
  await expect(panel.getByRole('progressbar', { name: 'Download progress' })).toHaveAttribute('value', '25');
  for (const [phase, text] of [['verifying', 'Verifying…'], ['staged', 'Staged']] as const) {
    model.data.status!.phase = phase;
    await page.clock.runFor(2000);
    await expect(panel).toContainText(text);
  }
  // A restart poll reads both the individual update and the device status. The
  // next timer is armed only after the second response, even when it fails.
  async function restartPoll(status: number) {
    const response = page.waitForResponse(res => new URL(res.url()).pathname === '/api/v1/app/update');
    await page.clock.runFor(2000);
    const result = await response;
    expect(result.status()).toBe(status);
    await result.finished();
  }
  model.data.status!.phase = 'activated';
  await restartPoll(200);
  await expect(panel).toContainText('Restarting…');
  model.offline = true;
  await restartPoll(502);
  await expect(panel).toContainText('Restarting…');
  await expect(panel.getByRole('alert')).toHaveCount(0);
  model.offline = false; model.missing = true;
  model.data.version = '1.2.0'; model.data.runtime.version = '1.2.0'; model.data.runtime.state = 'pending';
  Object.assign(model.data.runtime, { can_update: false, reasons: ['an update is already in progress'] });
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Awaiting confirmation');
  // Waiting for the new version to be confirmed is progress, not a reason the device cannot update.
  await expect(panel.getByRole('alert')).toHaveCount(0);
  await expect(panel).not.toContainText('cannot update itself');
  Object.assign(model.data.runtime, { can_update: true, reasons: [] });
  await expect(panel.getByText('Updated', { exact: true })).toHaveCount(0);
  model.data.runtime.state = 'confirmed'; model.data.runtime.version = '1.1.0';
  await restartPoll(200);
  await expect(panel).toContainText('Confirmed');
  await expect(panel.getByText('Updated', { exact: true })).toHaveCount(0);
  model.data.runtime.version = '1.2.0';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Updated', { exact: true })).toBeVisible();
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
  const reads = model.statusReads;
  await page.clock.runFor(6000);
  expect(model.statusReads).toBe(reads);
});

for (const shell of [false, true]) test('self unmanaged: adoption ' + (shell ? 'restarts the native shell' : 'shows the launch command'), async ({ page }) => {
  const model = await mock(page, 'self', false), operations: string[] = [];
  await page.addInitScript(shell => {
    let value: any;
    Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell }; } });
  }, shell);
  await page.route('**/api/shell', route => {
    const operation = route.request().postDataJSON().operation; operations.push(operation);
    return route.fulfill({ json: operation === 'status' ? { autostart: false, version: '1.1.0', platform: 'linux' } : {} });
  });
  const panel = await open(page);
  await expect(panel).toContainText('Remote updates require Cranibox to manage versions');
  await panel.getByRole('button', { name: 'Enable remote updates' }).click();
  await expect(panel).toContainText('Remote updates are enabled');
  expect(model.commands).toEqual([{ node: 'self', action: 'adopt' }]);
  if (shell) await expect.poll(() => operations.filter(value => value === 'restart')).toEqual(['restart']);
  else { await expect(panel).toContainText('cranibox update launch'); expect(operations).toEqual([]); }
  await expect(panel.getByRole('button', { name: 'Enable remote updates' })).toBeDisabled();
});

async function inDesktopApp(page: Page) {
  await page.addInitScript(() => {
    let value: any;
    Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell: true }; } });
  });
  await page.route('**/api/shell', route => route.fulfill({ json: { autostart: false, version: '1.1.0', platform: 'linux' } }));
}

test('inside the desktop app a local update also replaces the app, then everything restarts', async ({ page }) => {
  const model = await mock(page);
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  await inDesktopApp(page);
  const panel = await open(page);
  await expect(panel).toContainText('Desktop app');
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel).toContainText('The desktop app is updated too; Cranibox then restarts.');
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  expect(model.commands).toEqual([{ node: 'self', action: 'apply', spec: '1.2.0', full: true }]);
  // The app quits with its window: a lost connection is the expected outcome.
  model.offline = true;
  await page.clock.runFor(2000);
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Updating and restarting Cranibox…');
  await expect(panel.getByRole('alert')).toHaveCount(0);
});

test('an outdated desktop app is updated in place here and explained for another device', async ({ page }) => {
  const model = await mock(page);
  model.data.shell = { version: '1.0.0', api: 1, outdated: true, can_install: true, reason: null };
  await inDesktopApp(page);
  const panel = await open(page);
  await expect(panel).toContainText('The desktop app is older than this version');
  await panel.getByRole('button', { name: 'Full update' }).click();
  expect(model.commands).toEqual([{ node: 'self', action: 'apply', spec: '1.1.0', full: true }]);
});

test('a desktop app that cannot update itself and a partial full update are reported', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.shell = { version: '1.0.0', api: 0, outdated: true, can_install: false, reason: 'too old' };
  model.data.status = { ...update('done'), full: true, warning: 'The desktop app was not updated: unknown operation' };
  const panel = await open(page, remote);
  await expect(panel).toContainText('Open Cranibox on that device to finish the update.');
  await expect(panel.getByRole('button', { name: 'Full update' })).toHaveCount(0);
  await expect(panel).toContainText('The desktop app was not updated: unknown operation');
});

test('remote managed: selected channel and target confirmation', async ({ page }) => {
  const model = await mock(page, remote), panel = await open(page, remote);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByLabel('Update channel').selectOption('next');
  await panel.getByRole('button', { name: 'Update to 1.3.0-rc.1', exact: true }).click();
  await expect(panel).toContainText('Resolving version…');
  expect(model.commands).toEqual([{ node: remote, action: 'apply', spec: '1.3.0-rc.1' }]);
  model.data.status!.phase = 'done'; model.data.version = model.data.runtime.version = '1.3.0-rc.1';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Updated', { exact: true })).toBeVisible();
  await expect(page.getByRole('heading', { name: /^Home server node-/ })).toBeVisible();
});

test('a partial npm release blocks full updates until another source has both packages', async ({ page }) => {
  const model = await mock(page);
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  model.data.available_full = { latest: null, dev: available.dev, next: null };
  await inDesktopApp(page);
  const panel = await open(page);
  await panel.getByLabel('Download source').selectOption('npm');
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel).toContainText('matching desktop app is unavailable');
  expect(model.queries.at(-1)).toBe('?node=self&check=1&source=npm');
  await expect(panel.getByRole('button', { name: 'No version available' })).toBeDisabled();
  model.data.available_full.latest = available.latest;
  await panel.getByLabel('Download source').selectOption('github');
  await panel.getByRole('button', { name: 'Update to 1.2.0' }).click();
  expect(model.queries.at(-1)).toBe('?node=self&check=1&source=github');
  expect(model.commands).toEqual([{ node: 'self', action: 'apply', spec: '1.2.0', source: 'github', full: true }]);
});

test('each target remembers its source and channel across navigation', async ({ page }) => {
  const model = await mock(page, remote);
  const panel = await open(page, remote);
  await panel.getByLabel('Update channel').selectOption('dev');
  await panel.getByLabel('Download source').selectOption('npmmirror');
  await page.reload();
  await expect(panel.getByLabel('Update channel')).toHaveValue('dev');
  await expect(panel.getByLabel('Download source')).toHaveValue('npmmirror');
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.1-dev.7' }).click();
  expect(model.commands).toEqual([{ node: remote, action: 'apply', spec: '1.2.1-dev.7', source: 'npmmirror' }]);
});

test('remote unmanaged: enablement belongs on the target device', async ({ page }) => {
  await mock(page, remote, false);
  const panel = await open(page, remote);
  await expect(panel).toContainText('Enable remote updates on that device itself');
  await expect(panel.getByRole('button', { name: 'Enable remote updates' })).toHaveCount(0);
  await expect(panel.getByRole('button', { name: 'Roll back' })).toHaveCount(0);
});

for (const phase of ['failed', 'rolled_back'] as const) {
  for (const existing of [true, false]) test(phase + (existing ? ' last status' : ' while polling') + ' displays the error and stops polling', async ({ page }) => {
    const model = await mock(page);
    if (existing) model.data.status = { ...update(phase), error: 'Health probe did not respond' };
    const panel = await open(page);
    if (!existing) {
      await panel.getByRole('button', { name: 'Check for updates' }).click();
      await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
      await expect(panel).toContainText('Resolving version…');
      model.data.status = { ...update(phase), error: 'Health probe did not respond' };
      await page.clock.runFor(2000);
    }
    await expect(panel.getByRole('alert')).toContainText('Health probe did not respond');
    if (phase === 'rolled_back') await expect(panel.getByRole('alert')).toContainText('The new version was not healthy and was restored automatically');
    await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
    const reads = model.statusReads;
    await page.clock.runFor(6000);
    expect(model.statusReads).toBe(reads);
  });
}

test('cannot update: reasons disable apply, registry errors are notices', async ({ page }) => {
  const model = await mock(page);
  model.data.runtime.can_update = false; model.data.runtime.reasons = ['Read-only installation', 'No managed launcher'];
  model.availableError = 'Registry unavailable for dev';
  const panel = await open(page);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel.getByRole('button', { name: 'Update to 1.2.0', exact: true })).toBeDisabled();
  await expect(panel.getByRole('alert')).toContainText('Read-only installation');
  await expect(panel.getByRole('alert')).toContainText('No managed launcher');
  await expect(panel.getByRole('status')).toContainText('Registry unavailable for dev');
  expect(model.commands).toEqual([]);
});

test('unreachable remote: API error stays inside the panel and can be retried', async ({ page }) => {
  const model = await mock(page, remote); model.offline = true;
  const panel = await open(page, remote);
  await expect(panel.getByRole('alert')).toContainText('Device is unreachable or refused the request');
  await expect(page.getByRole('region', { name: 'System', exact: true })).toContainText('Device ID');
  model.offline = false;
  await panel.getByRole('button', { name: 'Retry' }).click();
  await expect(panel).toContainText('1.1.0');
  await expect(panel.getByRole('alert')).toHaveCount(0);
});

test('apply refusal keeps the API message visible', async ({ page }) => {
  const model = await mock(page); model.postError = 'The launcher is not writable';
  const panel = await open(page);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  await expect(panel.getByRole('alert')).toContainText('The launcher is not writable');
  expect(model.statusReads).toBe(0);
});

test('rollback requires confirmation and follows the returned update status', async ({ page }) => {
  const model = await mock(page), panel = await open(page);
  await panel.getByRole('button', { name: 'Roll back', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Roll back to the previous version?' });
  await dialog.getByRole('button', { name: 'Cancel' }).click();
  expect(model.commands).toEqual([]);
  await panel.getByRole('button', { name: 'Roll back', exact: true }).click();
  await dialog.getByRole('button', { name: 'Confirm rollback' }).click();
  await expect(dialog).not.toBeVisible();
  expect(model.commands).toEqual([{ node: 'self', action: 'rollback' }]);
  // An owner's rollback is not reported as an unhealthy version.
  await expect(panel.getByText('Rolling back', { exact: true })).toBeVisible();
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Restarting into the previous version');
  await expect(panel.getByRole('alert')).toHaveCount(0);
  model.data.version = model.data.runtime.version = '1.0.0';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Rolled back', { exact: true })).toBeVisible();
  await expect(panel.getByRole('alert')).toHaveCount(0);
  await expect(panel).not.toContainText('was not healthy');
});

test('a reopened panel shows a finished rollback as done', async ({ page }) => {
  const model = await mock(page);
  model.data.status = { ...update('rolled_back'), spec: 'rollback', from: '1.2.0', to: '1.1.0' };
  const panel = await open(page);
  await expect(panel.getByText('Rolled back', { exact: true })).toBeVisible();
  await expect(panel.getByRole('alert')).toHaveCount(0);
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
});

test('a manual DMG installation supersedes an older completed update without waiting for a restart', async ({ page }) => {
  const model = await mock(page);
  model.data.version = model.data.runtime.version = '1.2.2-dev.333';
  Object.assign(model.data.runtime, { os: 'macos', arch: 'aarch64' });
  model.data.shell = { version: '1.2.2-dev.333', api: 1, outdated: false, can_install: true, reason: null };
  model.data.status = { ...update('done'), from: '1.1.1-dev.314.approvals-switch.20261104', to: '1.2.2-dev.330' };
  await inDesktopApp(page);
  const panel = await open(page);
  await expect(panel).toContainText('Previous update: 1.1.1-dev.314.approvals-switch.20261104 → 1.2.2-dev.330');
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
  await expect(panel.getByRole('button', { name: 'Full update' })).toHaveCount(0);
  await page.clock.runFor(302000);
  await expect(panel).not.toContainText('Restarting…');
  await expect(panel.getByRole('alert')).toHaveCount(0);
  expect(model.statusReads).toBe(0);
  expect(model.commands).toEqual([]);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel.getByLabel('Update channel')).toBeEnabled();
});

test('a completed transaction superseded by a manual install stops active polling', async ({ page }) => {
  const model = await mock(page);
  model.data.status = update('activated');
  const panel = await open(page);
  await expect(panel).toContainText('Activated');
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Restarting…');
  model.data.status.phase = 'done';
  model.data.version = model.data.runtime.version = '1.3.0';
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Previous update: 1.1.0 → 1.2.0');
  await expect(panel).not.toContainText('Restarting…');
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
  const reads = model.statusReads;
  await page.clock.runFor(302000);
  expect(model.statusReads).toBe(reads);
  await expect(panel.getByRole('alert')).toHaveCount(0);
});

test('an old failure is not shown after a manual installation or after a day', async ({ page }) => {
  const model = await mock(page);
  model.data.version = model.data.runtime.version = '1.2.2-dev.334';
  model.data.status = { ...update('failed'), spec: 'dev', from: '1.1.1-dev.292', to: '1.1.1-dev.292',
    error: 'version 1.1.1-dev.292 is not newer than 1.1.1-dev.292; use force to retry or downgrade' };
  const panel = await open(page);
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
  await expect(panel).not.toContainText('1.1.1-dev.292');
  await expect(panel.getByRole('alert')).toHaveCount(0);
});

test('an in-progress update outside this panel is explained without a warning', async ({ page }) => {
  const model = await mock(page);
  Object.assign(model.data.runtime, { state: 'pending', can_update: false, reasons: ['an update is already in progress'] });
  const panel = await open(page);
  await expect(panel).toContainText('confirmed after about 20 seconds');
  await expect(panel.getByRole('alert')).toHaveCount(0);
});

test('restart times out after five minutes even if a poll never answers', async ({ page }) => {
  const model = await mock(page); model.data.status = update('activated');
  const panel = await open(page);
  await expect(panel).toContainText('Activated');
  await page.route('**/api/v1/app/update/update-1?*', () => {});
  await page.clock.runFor(2000);
  await page.clock.fastForward(298001);
  await expect(panel.getByRole('alert')).toContainText('could not be confirmed within 5 minutes');
  await expect(panel.getByRole('button', { name: 'Check for updates' })).toBeEnabled();
});

test('recovery reads automatic rollback from the overall status after a restart', async ({ page }) => {
  const model = await mock(page); model.data.status = update('activated'); model.missing = true;
  const panel = await open(page);
  await expect(panel).toContainText('Activated');
  model.data.status = { ...update('rolled_back'), error: 'Confirmation deadline expired' };
  await page.clock.runFor(2000);
  await expect(panel.getByRole('alert')).toContainText('Confirmation deadline expired');
  await expect(panel.getByText('Updated', { exact: true })).toHaveCount(0);
});

test('a lost activation response can recover without a per-update record', async ({ page }) => {
  const model = await mock(page), panel = await open(page);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  await expect(panel).toContainText('Resolving version…');
  model.missing = true; model.data.status = null;
  model.data.version = model.data.runtime.version = '1.2.0';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Updated', { exact: true })).toBeVisible();
});

test('leaving the panel stops its polling', async ({ page }) => {
  const model = await mock(page); model.data.status = update('downloading');
  const panel = await open(page);
  await expect(panel).toContainText('Downloading…');
  await page.getByRole('navigation', { name: 'Main navigation' }).getByRole('link', { name: 'Devices', exact: true }).click();
  await expect(panel).toHaveCount(0);
  const reads = model.statusReads;
  await page.clock.runFor(6000);
  expect(model.statusReads).toBe(reads);
});

test('Chinese update controls remain usable at mobile width', async ({ page }, testInfo) => {
  await mock(page);
  await page.setViewportSize({ width: 375, height: 850 });
  const panel = await open(page, 'self', true);
  await panel.getByRole('button', { name: '检查更新' }).click();
  await expect(panel.getByRole('button', { name: '更新到 1.2.0', exact: true })).toBeEnabled();
  await panel.getByLabel('更新频道').selectOption('dev');
  await expect(panel.getByRole('button', { name: '更新到 1.2.1-dev.7', exact: true })).toBeEnabled();
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
  await panel.screenshot({ path: testInfo.outputPath('updates-mobile.png'), animations: 'disabled' });
});

test('remote full update pins the selected release and waits for both versions', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.remote_full = true;
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  const panel = await open(page, remote);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  expect(model.commands).toEqual([{ node: remote, action: 'apply', spec: '1.2.0', full: true }]);
  model.data.version = model.data.runtime.version = '1.2.0';
  model.data.status!.phase = 'activated';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Updated', { exact: true })).toHaveCount(0);
  model.data.shell.version = '1.2.0';
  model.data.status!.phase = 'done';
  await page.clock.runFor(2000);
  await expect(panel.getByText('Updated', { exact: true })).toBeVisible();
});

test('dev channel does not offer a downgrade to an older release', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.runtime.version = model.data.version = '1.2.1-dev.12';
  const panel = await open(page, remote);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await expect(panel.getByLabel('Update channel')).toHaveValue('latest');
  await panel.getByLabel('Update channel').selectOption('dev');
  await expect(panel.getByRole('button', { name: 'Up to date' })).toBeDisabled();
  expect(model.commands).toEqual([]);
});


test('older peers keep their desktop app and receive no full flag', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  const panel = await open(page, remote);
  await expect(panel).toContainText('replace only the runtime');
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  expect(model.commands).toEqual([{ node: remote, action: 'apply', spec: '1.2.0' }]);
});

test('an active session blocks remote apply and rollback until a fresh check', async ({ page }) => {
  const model = await mock(page, remote);
  Object.assign(model.data.runtime, { can_update: false, reasons: ['Active remote sessions. Disconnect before restarting this device.'] });
  const panel = await open(page, remote);
  await expect(panel).toContainText('Remote sessions are active');
  const check = panel.getByRole('button', { name: 'Check for updates' });
  await check.click();
  const apply = panel.getByRole('button', { name: 'Update to 1.2.0', exact: true });
  await expect(apply).toBeDisabled();
  await expect(panel.getByRole('button', { name: 'Roll back' })).toBeDisabled();
  Object.assign(model.data.runtime, { can_update: true, reasons: [] });
  await check.click();
  await expect(apply).toBeEnabled();
  expect(model.commands).toEqual([]);
});

test('remote approval selects the matching request and retries exactly the reviewed update', async ({ page }) => {
  const model = await mock(page, remote);
  model.data.remote_full = true;
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  let approved = false;
  const request = (id: string) => ({
    request: { id, from: 'local-device', name: 'Local Mac', capability: 'update', state: 'pending',
      operation: { kind: 'update.install', risk: 'danger', summary: id + ' desktop + runtime' } },
    once_only: true, op_hash: 'hash-' + id,
  });
  await page.route('**/api/v1/app/access/remote', route => route.fulfill({ json: {
    approver: { owner_device: true, remote_enabled: true },
    devices: [{ node: remote, name: 'Office', requests: approved ? [] : [request('other'), request('selected')] }],
  } }));
  await page.route('**/api/v1/app/access/remote/decide', route => {
    expect(route.request().postDataJSON()).toEqual({ node: remote, request: 'selected', op_hash: 'hash-selected', decision: 'approve', scope: 'session' });
    approved = true;
    return route.fulfill({ json: { result: 'approved' } });
  });
  await page.route('**/api/v1/app/access/requests/selected?*', route => {
    expect(new URL(route.request().url()).searchParams.get('node')).toBe(remote);
    return route.fulfill({ json: { state: approved ? 'approved' : 'pending' } });
  });
  const command = { node: remote, action: 'apply', spec: '1.2.0', full: true };
  await page.route('**/api/v1/app/update', route => {
    if (approved) return route.fallback();
    expect(route.request().postDataJSON()).toEqual(command);
    return route.fulfill({ status: 403, json: { error: 'approval_required', capability: 'update', request_id: 'selected', expires_at: 1999999999 } });
  });
  const panel = await open(page, remote);
  await panel.getByRole('button', { name: 'Check for updates' }).click();
  await panel.getByRole('button', { name: 'Update to 1.2.0', exact: true }).click();
  await panel.getByRole('button', { name: 'Review update here' }).click();
  const review = page.getByRole('dialog');
  await expect(review).toContainText('selected desktop + runtime');
  await expect(review.getByText('Allow 1 hour')).toHaveCount(0);
  await review.getByRole('button', { name: 'Allow this once' }).click();
  await expect(review).toHaveCount(0);
  await page.clock.runFor(2000);
  await expect(panel).toContainText('Resolving version');
  expect(model.commands).toEqual([command]);
});

for (const full of [false, true]) test('direct signed update without a registry check, full=' + full, async ({ page }) => {
  const model = await mock(page, remote);
  model.data.remote_full = true;
  model.data.shell = { version: '1.1.0', api: 1, outdated: false, can_install: true, reason: null };
  model.data.direct_release = { version: '1.2.1-dev.9', size: 2097152, full };
  const panel = await open(page, remote);
  await expect(panel).toContainText('2.0 MiB');
  await panel.getByRole('button', { name: 'Send and update to 1.2.1-dev.9' }).click();
  await expect(panel).toContainText('Resolving version');
  expect(model.commands).toEqual([{ action: 'apply', node: remote, spec: '1.2.1-dev.9', direct: true, ...(full ? {full: true} : {}) }]);
  expect(model.queries.some(q => q.includes('check=1'))).toBeFalsy();
});
