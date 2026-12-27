import { expect, test, type Page } from '@playwright/test';

const server = 'node-0a1b2c3d4e5f60718293a4b5c6d7e8f9';

async function visit(page: Page, path: string) {
  await page.addInitScript(() => localStorage.setItem('cranibox.onboarded', '1'));
  await page.goto('/#/app/' + path);
  await expect(page.locator('main h1').first()).toBeVisible();
}

// Capture native launches without running a command or changing the user's agent configuration.
async function captureLaunches(page: Page) {
  const launches: unknown[] = [];
  await page.route('**/api/shell', route => {
    const body = route.request().postDataJSON();
    if (body.operation === 'open_terminal') launches.push(body);
    return route.fulfill({ json: {} });
  });
  await page.evaluate(() => { (window as any).workspaceWeb.shell = true; });
  return launches;
}

test('device filters, topology and the two sides of pairing', async ({ page }) => {
  await visit(page, 'home');
  await page.getByRole('link', { name: 'Full map' }).click();
  await expect(page.getByRole('button', { name: 'Map', exact: true })).toHaveAttribute('aria-pressed', 'true');
  await page.getByRole('button', { name: 'List', exact: true }).click();
  await page.getByRole('searchbox').fill('Studio');
  await expect(page.locator('.cx-device-list .cx-device')).toHaveCount(1);
  await page.getByRole('button', { name: 'Online only' }).click();
  await expect(page.getByText('No matching devices')).toBeVisible();
  await page.locator('main').getByRole('button', { name: 'Add device' }).click();
  const sheet = page.getByRole('dialog');
  await expect(sheet.getByRole('radio')).toHaveCount(3);
  await expect(sheet.getByRole('textbox')).toHaveCount(0);
  await sheet.getByRole('button', { name: 'Join a network' }).click();
  await expect(sheet.getByRole('radio')).toHaveCount(0);
  await expect(sheet.getByRole('textbox')).toBeVisible();
  await expect(sheet.getByRole('button', { name: 'Continue to verification' })).toBeDisabled();
});

test('a desktop-only host explains where to grant terminal and browser access', async ({ page }) => {
  let terminals = false;
  await page.route('**/api/v1/app/devices', async route => {
    const response = await route.fetch();
    const devices = await response.json();
    const host = devices.find((device: { node_id: string }) => device.node_id === server);
    Object.assign(host, { relation: 'host', same_identity: false, caps: { desktop: true, terminals, browser: false } });
    await route.fulfill({ response, json: devices });
  });
  await visit(page, 'device/' + server);
  const reason = page.getByText(/shares only its desktop/);
  await expect(reason).toBeVisible();
  const terminal = page.getByRole('button', { name: 'Open terminal', exact: true });
  await expect(terminal).toBeDisabled();
  await page.getByRole('navigation', { name: 'Device sections' }).getByRole('link', { name: 'Browser' }).click();
  await expect(page.getByText(/Enable browser sharing on that device/)).toBeVisible();
  terminals = true;
  await page.reload();
  await page.getByRole('navigation', { name: 'Device sections' }).getByRole('link', { name: 'Overview' }).click();
  await expect(terminal).toBeEnabled();
  await expect(reason).toHaveCount(0);
});

test('remote agent launch explicitly targets a fresh session with a draft command', async ({ page }) => {
  await visit(page, 'agents');
  const launches = await captureLaunches(page);
  await page.getByRole('button', { name: 'Home server' }).click();
  await expect(page.getByText(/Remote installation is unverified/)).toBeVisible();
  await expect(page.getByRole('button', { name: 'Connect MCP' })).toHaveCount(0);
  await page.locator('.cb-line').filter({ hasText: 'Claude Code' }).getByRole('link').click();
  const sheet = page.getByRole('dialog');
  await expect(sheet.getByRole('combobox').first()).toHaveValue(server);
  await expect(sheet.locator('code')).toHaveText('$ claude');
  await sheet.getByRole('textbox').fill('/tmp/my project');
  expect(launches).toHaveLength(0);
  await sheet.getByRole('button', { name: 'Open session' }).click();
  await expect.poll(() => launches).toEqual([{
    operation: 'open_terminal', node: 'direct:' + server, create: true, fresh: true, command: 'claude', cwd: '/tmp/my project',
  }]);
});

test('local agent changes require confirmation and switching targets clears the directory', async ({ page }) => {
  let writes = 0;
  await page.route('**/api/v1/app/agents/*', route => { writes++; return route.fulfill({ json: {} }); });
  await visit(page, 'agents');
  const claude = page.locator('.cb-line').filter({ hasText: 'Claude Code' });
  await claude.getByRole('button', { name: 'Connect MCP' }).click();
  const dialog = page.getByRole('dialog');
  await dialog.getByRole('button', { name: 'Cancel' }).click();
  expect(writes).toBe(0);
  await claude.getByRole('link').click();
  await dialog.getByRole('textbox').fill('/local');
  await dialog.getByRole('combobox').first().selectOption(server);
  await expect(dialog.getByRole('textbox')).toHaveValue('');
  await expect(dialog.getByRole('combobox').first().locator('option')).not.toContainText(['Studio']);
});

test('resume only requests sessions on the selected machine', async ({ page }) => {
  const nodes: string[] = [];
  await page.route('**/api/terminal/sessions', route => {
    const { node } = route.request().postDataJSON();
    nodes.push(node);
    return route.fulfill({ json: { installed: true, sessions: node === server ?
      [{ id: 'run-1', name: 'Code review', status: 'running', cwd: '/work', created_at: 1755000000 }] : [] } });
  });
  await visit(page, 'sessions');
  const launches = await captureLaunches(page);
  await expect(page.getByText('No sessions on this device')).toBeVisible();
  expect(nodes).not.toContain(server);
  await page.getByRole('button', { name: 'Home server' }).click();
  await page.getByRole('button', { name: 'Resume', exact: true }).click();
  await expect.poll(() => launches).toEqual([{ operation: 'open_terminal', node: 'direct:' + server, session: 'run-1' }]);
});

test('mobile home and launcher fit a narrow viewport', async ({ page }) => {
  await page.setViewportSize({ width: 375, height: 780 });
  await visit(page, 'home');
  await expect(page.locator('.cb-core-link')).toBeVisible();
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBe(375);
  await page.locator('.cx-page-head').getByRole('link', { name: 'New session' }).click();
  const sheet = page.getByRole('dialog');
  await expect(sheet).toBeVisible();
  expect(await sheet.evaluate(el => el.scrollWidth <= el.clientWidth)).toBe(true);
});

for (const command of ['', 'codex']) {
  test('launch a fresh ' + (command || 'shell') + ' while another session exists', async ({ page }) => {
    const sessions = [{ id: 'old', name: 'Previous', cwd: '/old', status: 'running', created_at: 1742000000 }];
    const input: string[] = [];
    await page.route('**/api/terminal/sessions', route => {
      const body = route.request().postDataJSON();
      if (body.operation === 'create') {
        const session = { id: 'fresh', name: body.name, cwd: '/work', status: 'running', created_at: 1761000000 };
        sessions.push(session);
        return route.fulfill({ json: { session } });
      }
      return route.fulfill({ json: { installed: true, sessions } });
    });
    await page.route('**/api/terminal/ticket', route => route.fulfill({ json: { ticket: 'fixture' } }));
    await page.routeWebSocket('**/api/terminal/ws*', socket => {
      socket.onMessage(data => {
        const msg = JSON.parse(data.toString());
        if (msg.type === 'input') input.push(msg.data);
      });
      socket.send(JSON.stringify({ type: 'ready' }));
    });
    await page.goto('/?window=terminal#/launch?create=1&fresh=1&cwd=%2Fwork&command=' + command);
    await expect.poll(() => sessions.length).toBe(2);
    await expect(page.locator('.terminal-pane').first()).toBeVisible();
    if (command) {
      const draft = page.locator('#command-fresh');
      await expect(draft).toBeEnabled();
      await expect(draft).toHaveValue(command);
      expect(input).toHaveLength(0);
      await draft.press('Enter');
      await expect.poll(() => input.join('')).toContain(command);
    }
  });
}

test('the network and primary pages fit across both themes and sidebar breakpoints', async ({ page }) => {
  await visit(page, 'home');
  for (const width of [375, 768, 861, 1024, 1440]) {
    await page.setViewportSize({ width, height: 800 });
    for (const theme of ['light', 'dark']) {
      await page.evaluate(theme => document.documentElement.dataset.theme = theme, theme);
      for (const path of ['home', 'agents', 'sessions', 'devices']) {
        await page.goto('/#/app/' + path);
        await expect(page.locator('main h1').first()).toBeVisible();
        expect(await page.evaluate(() => document.documentElement.scrollWidth), path + ' at ' + width).toBe(width);
      }
    }
  }
});

test('device list and map keep platform marks for aliases and offline devices', async ({ page }) => {
  await page.route('**/api/v1/app/devices', async route => {
    const response = await route.fetch();
    const devices = await response.json();
    const profiles = [
      { os: 'macos', name: 'Desk' },
      { os: 'windows', os_version: null, name: 'Server' },
      { os: null, os_version: 'Ubuntu 26.04', name: 'Offline', online: false },
    ];
    await route.fulfill({ json: devices.map((d, i) => ({ ...d, ...profiles[i] })) });
  });
  await visit(page, 'home');
  await page.getByRole('link', { name: 'Full map' }).click();
  const systems = ['macos', 'windows', 'linux'];
  for (const os of systems) await expect(page.locator('.cxg-icon [data-device-os="' + os + '"]').first()).toBeVisible();
  await page.getByRole('button', { name: 'List', exact: true }).click();
  for (const os of systems) await expect(page.locator('.cx-device-list [data-device-os="' + os + '"]').first()).toBeVisible();
});
