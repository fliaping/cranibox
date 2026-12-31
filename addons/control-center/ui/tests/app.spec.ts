import { test, expect, type Page } from '@playwright/test';

async function ready(page: Page, path: string) {
  // Skips the first-launch setup guide.
  await page.addInitScript(() => localStorage.setItem('cranibox.onboarded', '1'));
  await page.goto('/#' + path);
  await expect(page.locator('main h1').first()).toBeVisible();
}
const capabilities = {
  platform: 'macos',
  items: [
    { id: 'terminal', provider: { kind: 'pty', installed: true, running: true, version: '1.0', detail: null }, permissions: [], sharing: { enabled: true, address: null }, actions: ['disable', 'refresh'], error: null },
    { id: 'computer', provider: { kind: 'cua-driver', installed: false, running: false, version: null, detail: 'CuaDriver.app' }, permissions: [{ id: 'screen_recording', state: 'denied' }, { id: 'accessibility', state: 'unknown' }], sharing: { enabled: false, address: null }, actions: ['install_plan', 'request_permissions', 'open_settings', 'refresh'], error: null },
    { id: 'desktop', provider: { kind: 'macos-screen-sharing', installed: true, running: true, version: null, detail: null }, permissions: [{ id: 'screen_recording', state: 'granted' }], sharing: { enabled: false, address: '127.0.0.1:5900' }, actions: ['enable', 'open_settings', 'refresh'], error: null },
    { id: 'browser', provider: { kind: 'chrome', installed: true, running: false, version: '141', detail: null }, permissions: [{ id: 'screen_recording', state: 'not_required' }], sharing: { enabled: false, address: null }, actions: ['start', 'refresh'], error: 'Profile locked' },
  ],
};

test('one navigation: home shows peers, approvals and no hub wording', async ({ page }) => {
  // The setup guide opens by itself on nodes that send preferences; it never blocks.
  await page.goto('/#/app/setup');
  await expect(page.locator('main h1')).toHaveText('Welcome to CraniBox');
  await expect(page.getByRole('dialog')).toHaveCount(0);
  await page.getByRole('button', { name: 'Skip setup' }).click();
  await expect(page).toHaveURL(/#\/app\/home$/);
  await page.reload();
  await expect(page.locator('main h1')).toHaveText('My network');
  await expect(page.getByRole('region', { name: 'Connection overview' })).toContainText('Home server');
  await expect(page).toHaveTitle(/CraniBox/);
  const nav = page.getByRole('navigation', { name: 'Main navigation' });
  for (const name of ['Home', 'Devices', 'Inbox', 'Sessions', 'Agents', 'Settings']) {
    await expect(nav.locator(':scope > a').filter({ hasText: new RegExp('^' + name) })).toBeVisible();
  }
  await expect(nav.locator(':scope > a')).toHaveCount(6);
  await expect(page.locator('body')).not.toContainText(/\bHub\b|常驻节点|Advanced/);
  await nav.getByRole('link', { name: 'Devices', exact: true }).click();
  await expect(page.locator('.cx-summary')).toContainText('other devices online');
  // A row offers only what the device lets you open, and says so when that is nothing.
  const server = page.getByRole('region', { name: 'Home server', exact: true });
  await expect(server).toContainText('Relayed · 38 ms');
  for (const name of ['Terminal', 'Desktop', 'Sessions']) await expect(server.getByRole('button', { name, exact: true })).toBeEnabled();
  await expect(server.getByRole('button', { name: 'Browser', exact: true })).toHaveCount(0);
  await expect(page.getByRole('region', { name: 'MacBook Pro', exact: true }).getByRole('link', { name: 'Sharing' })).toHaveCount(0);
  const studio = page.getByRole('region', { name: 'Studio', exact: true });
  await expect(studio).toContainText('Offline');
  await expect(studio.getByRole('button', { name: 'Rename Studio' })).toBeVisible();
  await expect(studio.getByRole('button', { name: /Terminal|Desktop|Browser/ })).toHaveCount(0);
  await expect(page.locator('.cx-approval-strip')).toContainText('Verify a new device');
  await page.goto('/#/app/home');
  await expect(page.locator('.cx-approval-strip')).toContainText('Review inbox');
  await page.getByRole('link', { name: /Review/ }).click();
  await expect(page).toHaveURL(/#\/app\/inbox$/);
});

test('device detail has action shortcuts, files, activity and access tabs', async ({ page }) => {
  await ready(page, '/app/devices');
  const launches: unknown[] = [];
  await page.route('**/api/desktop/page', route => {
    const body = route.request().postDataJSON();
    launches.push(body);
    return route.fulfill({ json: body.window ? { opened: true } : { url: 'about:blank', protocol: 'selkies' } });
  });
  await page.evaluate(() => { (window as any).workspaceWeb.shell = true; });
  const server = page.getByRole('region', { name: 'Home server', exact: true });
  await server.getByRole('button', { name: 'Desktop', exact: true }).click();
  await expect.poll(() => launches).toEqual([{ node: expect.stringMatching(/^node-0a1b/), local: false, window: true }]);
  await expect(page).toHaveURL(/#\/app\/devices$/);
  await expect(page.locator('.vnc-toolbar')).toHaveCount(0);
  await server.locator('.cx-device-name').click();
  const tabs = page.getByRole('navigation', { name: 'Device sections' });
  await expect(tabs.getByRole('link')).toHaveText(['Overview', 'Files', 'Activity', 'Access']);
  await expect(page.getByRole('button', { name: 'Remote desktop', exact: true })).toBeEnabled();
  // Direct desktop links remain valid, including links from Android.
  await page.evaluate(() => { location.hash += '/desktop'; });
  await expect(page.getByRole('button', { name: 'Open in new window' })).toBeEnabled();
  await page.getByRole('button', { name: 'Show here' }).click();
  await expect(page.locator('.vnc-protocol')).toHaveText('Selkies');
  await page.getByRole('button', { name: 'Open in new window' }).click();
  await expect.poll(() => launches.length).toBe(3);
  expect(launches[2]).toEqual(launches[0]);
  await expect(page.locator('.vnc-frame')).toHaveCount(0);
  await tabs.getByRole('link', { name: 'Activity', exact: true }).click();
  await expect(page.getByRole('region', { name: 'Operation log' })).toBeVisible();
  await tabs.getByRole('link', { name: 'Overview', exact: true }).click();
  await expect(page.getByRole('region', { name: 'Connection', exact: true })).toContainText('Relayed (end-to-end encrypted)');
  await expect(page.getByRole('region', { name: 'System', exact: true })).toContainText('Device ID');
});

test('device detail has one desktop control with a system browser alternative', async ({ page }) => {
  const url = 'http://127.0.0.1:32123/desktop-test';
  const requests: unknown[] = [], opened: unknown[] = [];
  await page.route('**/api/desktop/page', route => {
    requests.push(route.request().postDataJSON());
    return route.fulfill({ json: { url } });
  });
  await page.route('**/api/shell', route => {
    const command = route.request().postDataJSON();
    if (command.operation === 'open_external') opened.push(command);
    return route.fulfill({ json: {} });
  });
  await ready(page, '/app/devices');
  await page.evaluate(() => { (window as any).workspaceWeb.shell = true; });
  const server = page.getByRole('region', { name: 'Home server', exact: true });
  const options = page.getByRole('button', { name: 'Desktop opening options' });
  await server.getByRole('button', { name: 'Desktop opening options' }).click();
  await expect(page.getByRole('menuitem')).toHaveText(['Open in new window', 'Open in browser']);
  await page.keyboard.press('Escape');
  await expect(page.getByRole('menu')).toHaveCount(0);
  expect(requests).toHaveLength(0);
  await server.locator('.cx-device-name').click();
  // The list and detail use the same split button. Wait for the new page
  // before focusing its menu, or the list can unmount between ArrowUp and Enter.
  await expect(page.getByRole('navigation', { name: 'Device sections' })).toBeVisible();
  const targetNode = new URL(page.url()).hash.split('/').pop();
  await expect(page.getByRole('button', { name: 'Open in browser' })).toHaveCount(0);
  await options.press('ArrowUp');
  await expect(page.getByRole('menuitem', { name: 'Open in browser' })).toBeFocused();
  await page.keyboard.press('Enter');
  await expect.poll(() => requests).toEqual([{ node: targetNode, local: false }]);
  await expect.poll(() => opened).toEqual([{ operation: 'open_external', url }]);
  await expect(options).toHaveAttribute('aria-expanded', 'false');
  await expect(page.locator('.vnc-frame')).toHaveCount(0);
});

test('device detail has a browser tab option on the web and hands off to native desktop screen on Android', async ({ page }) => {
  const url = 'http://127.0.0.1:32123/desktop-test';
  await page.context().route(url, route => route.fulfill({ body: 'Viewer' }));
  await page.route('**/api/desktop/page', route => route.fulfill({ json: { url, protocol: 'tailremote' } }));
  await ready(page, '/app/home');
  const row = page.locator('.cb-line').filter({ hasText: 'Home server' });
  await row.getByRole('button', { name: 'Desktop opening options' }).click();
  const popup = page.waitForEvent('popup');
  await page.getByRole('menuitem', { name: 'Open in browser' }).click();
  const tab = await popup;
  await expect(tab).toHaveURL(url);
  expect(await tab.evaluate(() => window.opener === null)).toBe(true);
  await tab.close();
  await expect(page).toHaveURL(/#\/app\/home$/);
  await page.addInitScript(() => Object.defineProperty(navigator, 'userAgent', { value: 'CraniBoxAndroid/0.2' }));
  let androidDesktopUrl = '';
  await page.route('**/__cranibox/android/desktop*', route => {
    androidDesktopUrl = route.request().url();
    return route.fulfill({ status: 200, body: 'Android native desktop handoff' });
  });
  await page.reload();
  await expect(row.getByRole('button', { name: 'Remote desktop', exact: true })).toBeVisible();
  await expect(row.getByRole('button', { name: 'Desktop opening options' })).toHaveCount(0);
  await row.getByRole('button', { name: 'Remote desktop', exact: true }).click();
  await expect.poll(() => androidDesktopUrl).toContain('/__cranibox/android/desktop?node=');
  expect(androidDesktopUrl).toContain('name=Home%20server');
});

test('per-device access saves target-owned capability modes', async ({ page }) => {
  const node = 'node-0a1b2c3d4e5f60718293a4b5c6d7e8f9';
  const capabilities = Object.fromEntries(['messages', 'terminals', 'exec', 'projects', 'desktop', 'computer', 'browser', 'update', 'spaces', 'activity', 'llm', 'vault'].map(cap => [cap, 'ask']));
  let saved: unknown = null;
  await page.route('**/api/v1/app/access', route => route.fulfill({ json: { peers: [{ node, name: 'Home server', capabilities }], pending: [], sessions: [], approvals: [] } }));
  await page.route('**/api/v1/app/access/' + node, route => { saved = route.request().postDataJSON(); return route.fulfill({ json: {} }); });
  await ready(page, '/app/device/' + node + '/access');
  await expect(page.getByRole('heading', { name: 'Home server can use this device to…' })).toBeVisible();
  const screen = page.getByRole('region', { name: 'Screen', exact: true });
  await screen.getByRole('button', { name: 'Allow', exact: true }).first().click();
  await expect(screen.getByRole('alert')).toContainText('without asking');
  await page.getByRole('button', { name: 'Save', exact: true }).click();
  await expect.poll(() => saved).toMatchObject({ computer: 'allow', desktop: 'allow', terminals: 'ask' });
});

test('guest access uses target-owned modes and removal revokes its permissions', async ({ page }) => {
  const node = 'node-3d4e5f60718293a4b5c6d7e8f90a1b2c';
  await page.route('**/api/v1/app/access', route => route.fulfill({ json: { peers: [{ node, name: 'Alex', capabilities: { messages: 'allow', llm: 'off' } }], pending: [], sessions: [], approvals: [] } }));
  await ready(page, '/app/device/' + node + '/access');
  const messages = page.getByRole('region', { name: 'Messages & tasks', exact: true });
  await expect(messages.getByRole('button', { name: 'Allow', exact: true }).first()).toHaveAttribute('aria-pressed', 'true');
  await page.getByRole('navigation', { name: 'Device sections' }).getByRole('link', { name: 'Overview', exact: true }).click();
  const remove = page.getByRole('region', { name: 'Remove device', exact: true });
  await expect(remove).toContainText('Revoke every permission of this guest device');
  await remove.getByRole('button', { name: 'Remove…' }).click();
  await expect(remove.getByRole('link', { name: 'Remove with recovery code' })).toHaveCount(0);
  const removed = page.waitForRequest(request => request.method() === 'PUT' && /\/devices\/node-3d4e/.test(request.url()));
  await remove.getByRole('button', { name: /^Remove Alex/ }).click();
  expect((await removed).postDataJSON()).toEqual({ revoke: true });
});

test('removing one of my devices points lost devices to the recovery code', async ({ page }) => {
  await ready(page, '/app/device/node-0a1b2c3d4e5f60718293a4b5c6d7e8f9');
  const remove = page.getByRole('region', { name: 'Remove device', exact: true });
  await remove.getByRole('button', { name: 'Remove…' }).click();
  await expect(remove).toContainText('lost or stolen');
  await expect(remove.getByRole('link', { name: 'Remove with recovery code' })).toHaveAttribute('href', '#/app/identity');
});

test('recovery uses a passphrase the owner chooses, checked before it is sent', async ({ page }) => {
  let identity = { code: 'cbo-aaaa-bbbb-cccc-dddd', owner_pub: 'ab', recovery: false, recovery_kind: null, epoch: 1, members: 2 };
  let sent: unknown = null;
  await page.route('**/api/v1/app/identity', route => route.fulfill({ json: identity }));
  await page.route('**/api/v1/app/identity/recovery', route => {
    sent = route.request().postDataJSON();
    identity = { ...identity, recovery: true, recovery_kind: 'passphrase' as never };
    return route.fulfill({ json: { code: null, identity } });
  });
  await ready(page, '/app/identity');
  const card = page.getByRole('region', { name: 'Recovery passphrase', exact: true });
  const set = card.getByRole('button', { name: 'Set recovery passphrase' });
  await card.getByLabel('Recovery passphrase', { exact: true }).fill('too short');
  await expect(card).toContainText('At least 12 characters');
  await expect(set).toBeDisabled();
  await card.getByLabel('Recovery passphrase', { exact: true }).fill('my cat sleeps on the piano');
  await card.getByLabel('Enter it again').fill('my cat sleeps on the pian0');
  await expect(card).toContainText('The two entries differ');
  await card.getByLabel('Enter it again').fill('my cat sleeps on the piano');
  await set.click();
  await expect.poll(() => sent).toEqual({ passphrase: 'my cat sleeps on the piano' });
  await expect(card).toContainText('A recovery passphrase is set.');
  await expect(page.getByRole('region', { name: 'Remove a lost device' }).getByLabel('Recovery passphrase')).toHaveAttribute('type', 'password');
});

test('a paired device in another identity explains that pairing as your own device merges identities', async ({ page }) => {
  // Demo fixtures: Studio is paired but in another identity; Home server is one of mine.
  const studio = { node_id: 'node-2c3d4e5f60718293a4b5c6d7e8f90a1b' }, server = { node_id: 'node-0a1b2c3d4e5f60718293a4b5c6d7e8f9' };
  await ready(page, '/app/device/' + studio.node_id);
  const card = page.getByRole('region', { name: 'Not in your identity', exact: true });
  await expect(card).toContainText('model subscriptions do not sync');
  await expect(card).toContainText('Pairing as one of your own devices merges identities');
  await expect(card.getByRole('button')).toHaveCount(0);
  await page.goto('/#/app/device/' + server.node_id);
  await expect(page.getByRole('region', { name: 'Not in your identity', exact: true })).toHaveCount(0);
});
test('setup guide asks for every permission in one pass', async ({ page }) => {
  const calls: string[] = [];
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: { ...capabilities, items: capabilities.items.map(item => item.id === 'computer' ? { ...item, provider: { ...item.provider, installed: true }, actions: ['enable', 'request_permissions', 'open_settings', 'refresh'] } : item) } }));
  await page.route('**/api/v1/app/capabilities/*/*', route => {
    const [, , , , , id, action] = new URL(route.request().url()).pathname.split('/');
    calls.push(id + ':' + action);
    return route.fulfill({ json: {} });
  });
  await page.goto('/#/app/setup');
  await expect(page.locator('main h1')).toHaveText('Welcome to CraniBox');
  await expect(page.getByRole('heading', { name: 'Connect your other devices' })).toBeVisible();
  const features = page.getByRole('region', { name: 'Core capabilities' });
  await expect(features).toContainText('Remote desktop');
  await expect(features).toContainText('Wireless extended screen');
  await expect(features).toContainText('Agent Shell & remote terminals');
  await expect(features).toContainText('Encrypted peer file transfer');
  await expect(features).toContainText('Approvals & access governance');
  await page.getByRole('button', { name: 'Next', exact: true }).click();
  await page.getByRole('button', { name: 'Turn on all' }).click();
  await expect.poll(() => calls).toEqual(['desktop:enable', 'computer:request_permissions', 'computer:enable']);
  await page.getByRole('button', { name: 'Next', exact: true }).click();
  await expect(page.getByRole('heading', { name: /Your identity/ })).toBeVisible();
});

test('setup guide reviews the Computer Use install plan in the page', async ({ page }) => {
  const calls: string[] = [];
  let installed = false;
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: { ...capabilities, items: capabilities.items.map(item => item.id === 'computer' ? { ...item, provider: { ...item.provider, installed } } : item) } }));
  await page.route('**/api/v1/app/capabilities/*/*', route => {
    const [, , , , , id, action] = new URL(route.request().url()).pathname.split('/');
    calls.push(id + ':' + action + ':' + JSON.stringify(route.request().postDataJSON()));
    if (action === 'install_plan') return route.fulfill({ json: { plan_id: 'plan-1', commands: ['curl -fsSL https://example.test/install.sh | sh'], url: 'https://example.test/install.sh', expires_at: Math.floor(Date.now() / 1000) + 600 } });
    if (action === 'install') installed = true;
    return route.fulfill({ json: {} });
  });
  // Native dialogs never appear in the macOS app, so the guide must not rely on one.
  page.on('dialog', dialog => { throw new Error('native dialog: ' + dialog.message()); });
  await page.goto('/#/app/setup?step=permissions');
  const row = page.getByRole('listitem').filter({ hasText: 'Computer Use' });
  await row.getByRole('button', { name: 'Install…', exact: true }).click();
  const sheet = page.getByRole('dialog', { name: 'Review the install plan' });
  await expect(sheet).toContainText('curl -fsSL https://example.test/install.sh | sh');
  await expect(sheet).toContainText('https://example.test/install.sh');
  await sheet.getByRole('button', { name: 'Run install', exact: true }).click();
  await expect.poll(() => calls.at(-1)).toBe('computer:install:{"plan_id":"plan-1"}');
  await expect(sheet).toHaveCount(0);
  await expect(row.getByRole('button', { name: 'Install…', exact: true })).toHaveCount(0);
});

test('capabilities page shows providers, permissions, sharing and reviews install plans', async ({ page }) => {
  const calls: string[] = [];
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: capabilities }));
  await page.route('**/api/v1/app/capabilities/*/*', route => {
    const url = new URL(route.request().url()), [, , , , , id, action] = url.pathname.split('/');
    calls.push(id + ':' + action + ':' + JSON.stringify(route.request().postDataJSON()));
    if (action === 'install_plan') return route.fulfill({ json: { plan_id: 'plan-1', commands: ['curl -fsSL https://example.test/install.sh | sh'], url: 'https://example.test/install.sh', expires_at: Math.floor(Date.now() / 1000) + 600 } });
    const item = capabilities.items.find(entry => entry.id === id)!;
    if (action === 'install') return route.fulfill({ json: { ...item, provider: { ...item.provider, installed: true, running: true }, actions: ['refresh'] } });
    if (action === 'enable') return route.fulfill({ json: { ...item, sharing: { ...item.sharing, enabled: true } } });
    return route.fulfill({ json: item });
  });
  await ready(page, '/app/this');
  await expect(page.locator('main h1')).toHaveText('Capabilities & permissions');
  await expect(page.getByText('macOS', { exact: true })).toBeVisible();
  const computer = page.getByRole('region', { name: 'Computer Use', exact: true });
  await expect(computer).toContainText('Not installed');
  await expect(computer).toContainText('Screen Recording');
  await expect(computer.locator('.cx-perm-row')).toHaveCount(1);
  await computer.getByRole('button', { name: 'Enable', exact: true }).click();
  await expect.poll(() => calls.at(-1)).toBe('computer:request_permissions:{"permission":"screen_recording"}');
  await computer.getByRole('button', { name: 'Install…', exact: true }).click();
  const sheet = page.getByRole('dialog', { name: 'Review the install plan' });
  await expect(sheet).toContainText('curl -fsSL https://example.test/install.sh | sh');
  await sheet.getByRole('button', { name: 'Run install', exact: true }).click();
  await expect.poll(() => calls.at(-1)).toBe('computer:install:{"plan_id":"plan-1"}');
  await expect(computer).toContainText('Running');
  const desktop = page.getByRole('region', { name: 'Remote desktop', exact: true });
  await desktop.getByText('Share this capability').click();
  await expect.poll(() => calls.at(-1)).toBe('desktop:enable:{}');
  await expect(desktop).toContainText('Shared');
  await expect(page.getByRole('region', { name: 'Browser', exact: true })).toContainText('Profile locked');
});

test('a granted switch that macOS does not honour can reset Computer Use permission records', async ({ page }) => {
  const calls: string[] = [];
  const embedded = { ...capabilities, items: capabilities.items.map(item => item.id === 'computer' ? { ...item, provider: { ...item.provider, kind: 'cua-embedded', installed: true }, actions: ['start', 'enable', 'request_permissions', 'open_settings', 'reset_permissions', 'refresh'] } : item) };
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: embedded }));
  await page.route('**/api/v1/app/capabilities/*/*', route => {
    const [, , , , , id, action] = new URL(route.request().url()).pathname.split('/');
    calls.push(id + ':' + action);
    return route.fulfill({ json: embedded.items.find(entry => entry.id === id) });
  });
  await ready(page, '/app/this');
  const computer = page.getByRole('region', { name: 'Computer Use', exact: true });
  await expect(computer).toContainText('If Cranibox is not listed, click +');
  await computer.locator('summary').click();
  page.once('dialog', dialog => dialog.dismiss());
  await computer.getByRole('button', { name: 'Reset Screen Recording', exact: true }).click();
  expect(calls).toEqual([]);
  page.once('dialog', dialog => { expect(dialog.message()).toContain("only Cranibox’s Screen Recording"); void dialog.accept(); });
  await computer.getByRole('button', { name: 'Reset Screen Recording', exact: true }).click();
  await expect.poll(() => calls).toEqual(['computer:reset_permissions']);
});

test('device messages show in Chinese and a stopped Screen Sharing offers its settings', async ({ page }) => {
  const opened: string[] = [];
  const stopped = { ...capabilities, items: capabilities.items.map(item => item.id === 'desktop' ? { ...item, provider: { ...item.provider, kind: 'screen_sharing', running: false, detail: 'Turn on Screen Sharing in System Settings → General → Sharing.' }, actions: ['open_settings', 'refresh'] } : item) };
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: stopped }));
  await page.route('**/api/v1/app/capabilities/*/*', route => { opened.push(new URL(route.request().url()).pathname.split('/').slice(-2).join(':')); return route.fulfill({ json: {} }); });
  await page.addInitScript(() => localStorage.setItem('cranibox.language', 'zh-cn'));
  await ready(page, '/app/this');
  const desktop = page.getByRole('region', { name: '远程桌面', exact: true });
  await expect(desktop).toContainText('macOS 屏幕共享');
  await expect(desktop).toContainText('在「系统设置 → 通用 → 共享」中打开「屏幕共享」。');
  await desktop.getByRole('button', { name: '打开共享设置' }).click();
  await expect.poll(() => opened).toContain('desktop:open_settings');
});

test('capabilities page explains when the node does not offer it yet', async ({ page }) => {
  // Older nodes answer 404 for the capability API.
  await page.route('**/api/v1/app/capabilities', route => route.fulfill({ status: 404, contentType: 'application/json', body: '{"code":"not_found","message":"Not found"}' }));
  await ready(page, '/app/this');
  await expect(page.getByRole('heading', { name: 'Capability management is not available on this node yet' })).toBeVisible();
});

test('device pairing uses the invitation and SAS confirmation contract', async ({ page }) => {
  await ready(page, '/app/devices');
  await page.getByRole('button', { name: 'Add device', exact: true }).first().click();
  await page.getByRole('button', { name: 'Create QR code and link', exact: true }).click();
  const link = await page.getByLabel('Invitation link', { exact: true }).inputValue();
  expect(link.startsWith('cranibox://pair/')).toBe(true);
  await page.getByRole('button', { name: 'Join a network' }).click();
  await page.getByLabel('Pairing link or server address', { exact: true }).fill(link);
  await page.getByRole('button', { name: 'Continue to verification', exact: true }).click();
  await expect(page.locator('.cx-sas code')).toHaveText(/[0-9]{4}-[0-9]{4}-[0-9]{4}/);
  const confirmed = page.waitForRequest(request => request.url().includes('/confirm') && request.method() === 'POST');
  await page.getByRole('button', { name: 'Codes match', exact: true }).click();
  expect((await confirmed).postDataJSON()).toEqual({ match: true });
  await expect(page.getByRole('status').filter({ hasText: 'Device paired' })).toBeVisible();
});

test('subscription setup sends regional key and enables one chosen device', async ({ page }) => {
  await ready(page, '/app/models');
  await page.getByRole('button', { name: 'Add subscription', exact: true }).click();
  const dialog = page.getByRole('dialog');
  await dialog.getByRole('button', { name: 'API key', exact: true }).click();
  await dialog.getByRole('combobox', { name: 'Service region', exact: true }).selectOption('cn');
  await dialog.getByLabel('Name (optional)', { exact: true }).fill('Personal test account');
  await dialog.getByLabel('API key', { exact: true }).fill('fake-personal-test-key');
  const saved = page.waitForRequest(request => request.url().endsWith('/models/accounts') && request.method() === 'POST');
  await dialog.getByRole('button', { name: 'Save subscription', exact: true }).click();
  expect((await saved).postDataJSON()).toMatchObject({ kind: 'api_key', preset: 'deepseek', region: 'cn', key: 'fake-personal-test-key' });
  await expect(page.getByRole('heading', { name: 'Personal test account', exact: true })).toBeVisible();
  const account = page.locator('.cx-card').filter({ has: page.getByRole('heading', { name: 'DeepSeek', exact: true }) });
  // The list starts open when an earlier test already chose several devices.
  const individually = account.locator('details').filter({ hasText: 'Choose devices individually' });
  if (await individually.getAttribute('open') === null) await individually.locator('summary').click();
  const enable = page.waitForRequest(request => request.url().includes('/enable') && request.method() === 'POST');
  await account.getByRole('checkbox', { name: /^Studio\b/ }).click();
  expect((await enable).postDataJSON()).toMatchObject({ on: true, all_nodes: null });
  await expect(page.locator('body')).not.toContainText('fake-personal-test-key');
});

test('all six agents can select an available model with DSH recommended', async ({ page }) => {
  await ready(page, '/app/models');
  await expect(page.locator('.pa-agent-row')).toHaveCount(6);
  await expect(page.locator('.pa-agent-row').first()).toContainText('Recommended · Default');
  const saved = page.waitForRequest(request => request.url().endsWith('/agents/pi') && request.method() === 'PUT');
  await page.getByRole('combobox', { name: 'Pi model', exact: true }).selectOption('deepseek/deepseek-chat');
  expect((await saved).postDataJSON()).toEqual({ managed: true, model: 'deepseek/deepseek-chat' });
});

test('inbox approval cards remove a request only after a decision', async ({ page }) => {
  await ready(page, '/app/inbox');
  await expect(page.getByRole('navigation', { name: 'Sections' })).toContainText('Tasks');
  const card = page.locator('.cx-approval').filter({ hasText: 'Agent requests a tool' });
  await expect(card).toContainText('rm -rf build/');
  const decision = page.waitForRequest(request => request.url().endsWith('/approvals/apr-2') && request.method() === 'POST');
  await card.getByRole('button', { name: 'Deny', exact: true }).click();
  expect((await decision).postDataJSON()).toEqual({ decision: 'deny' });
  await expect(card).toHaveCount(0);
  await page.getByRole('button', { name: 'Connected', exact: true }).click();
  await expect(page.getByRole('dialog', { name: 'Current status' })).toBeVisible();
});

test('settings switch theme and language for every page and fit 360px', async ({ page }) => {
  await page.setViewportSize({ width: 360, height: 780 });
  await ready(page, '/app/settings');
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
  await page.getByRole('button', { name: 'Dark', exact: true }).click();
  await expect(page.locator('html')).toHaveAttribute('data-theme', 'dark');
  await page.getByRole('combobox', { name: 'Language' }).selectOption('zh-cn');
  await expect(page.locator('main h1')).toHaveText('通用');
  // Changing the language reloads the page; wait for the reloaded document.
  await expect(page.locator('html')).toHaveAttribute('lang', 'zh-cn');
  await page.goto('/#/app/devices');
  await expect(page.locator('main h1')).toHaveText('设备');
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
  // The navigation switches back without opening settings.
  await page.getByRole('button', { name: '打开导航' }).click();
  await page.getByRole('dialog', { name: '导航' }).getByRole('button', { name: '切换到 English' }).click();
  await expect(page.locator('main h1')).toHaveText('Devices');
  await page.getByRole('button', { name: 'Open navigation' }).click();
  await page.getByRole('dialog', { name: 'Navigation' }).getByRole('button', { name: 'Switch to 中文' }).click();
  await expect(page.locator('main h1')).toHaveText('设备');
  await page.getByRole('button', { name: '打开导航' }).click();
  await expect(page.getByRole('dialog', { name: '导航' }).getByRole('link', { name: '设置', exact: true })).toBeVisible();
  await page.evaluate(() => localStorage.removeItem('cranibox.language'));
});

test('workspace consoles live under This device and old bookmarks keep working', async ({ page }) => {
  await ready(page, '/app/advanced');
  await expect(page).toHaveURL(/#\/overview$/);
  await expect(page.getByRole('navigation', { name: 'Workspace' })).toContainText('Services');
  await page.goto('/#/app/devices');
  await expect(page.locator('main h1')).toHaveText('Devices');
  await page.goto('/#/nodes');
  await expect(page.locator('main h1')).toHaveText('Network');
  // Network settings sit with the other settings, not beside the device list.
  await expect(page.getByRole('navigation', { name: 'Main navigation' }).getByRole('link', { name: 'Settings' })).toHaveAttribute('aria-current', 'page');
  // Only network settings: devices, identity and pairing live on their own pages.
  for (const name of ['Connection', 'Relays']) await expect(page.getByRole('region', { name, exact: true })).toBeVisible();
  await expect(page.getByRole('region', { name: 'Identity', exact: true })).toHaveCount(0);
  await expect(page.getByRole('button', { name: /Add device|Start pairing/ })).toHaveCount(0);
  await expect(page.getByText('Other networks (optional)')).toBeVisible();
  await page.goto('/#/desktop');
  await expect(page.getByRole('navigation', { name: 'Workspace' })).toContainText('Desktop');
});

test('desktop app settings use the shell API and confirm before quitting', async ({ page }) => {
  await page.addInitScript(() => {
    let value: any;
    Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell: true }; } });
  });
  const operations: any[] = [];
  await page.route('**/api/shell', route => {
    const body = route.request().postDataJSON(); operations.push(body);
    if (body.operation === 'status' || body.operation === 'autostart') return route.fulfill({ json: { autostart: body.operation === 'autostart' ? body.enabled : false, version: '0.9.0', platform: 'macos' } });
    if (body.operation === 'mcp_config') return route.fulfill({ json: { mcpServers: { cranibox: { command: 'cranibox', args: ['mcp'] } } } });
    const program = '/Applications/Cranibox.app/Contents/MacOS/cranibox';
    if (body.operation === 'command_line') return route.fulfill({ json: { program, command: null, ready: false, installable: true } });
    if (body.operation === 'install_command_line') return route.fulfill({ json: { program, command: '/usr/local/bin/cranibox', ready: true, installable: false } });
    return route.fulfill({ json: {} });
  });
  await ready(page, '/app/settings');
  const app = page.getByRole('region', { name: 'Desktop app', exact: true });
  await expect(app).toContainText('Cranibox 0.9.0 · macos');
  // The app is also the cranibox command; on macOS it links itself onto PATH when asked.
  await expect(app).toContainText('cranibox is not on PATH yet.');
  await app.getByRole('button', { name: 'Install command line tool' }).click();
  await expect(app).toContainText('Run cranibox in a terminal to control this same device.');
  expect(operations.at(-1)).toEqual({ operation: 'install_command_line' });
  await expect(app.getByRole('button', { name: 'Install command line tool' })).toHaveCount(0);
  await app.getByText('Start at login').click();
  await expect.poll(() => operations.at(-1)).toEqual({ operation: 'autostart', enabled: true });
  await expect(app.getByRole('switch', { name: /Start at login/ })).toBeChecked();
  await app.getByRole('button', { name: 'Quit Cranibox' }).click();
  await page.getByRole('dialog', { name: 'Quit Cranibox?' }).getByRole('button', { name: 'Cancel' }).click();
  expect(operations.some(item => item.operation === 'quit')).toBe(false);
  await page.getByRole('navigation', { name: 'Sections' }).getByRole('link', { name: 'Agent access' }).click();
  const mcp = page.getByRole('region', { name: 'Agent access (MCP config)', exact: true });
  await mcp.getByRole('checkbox', { name: 'Include managed run tools' }).check();
  await mcp.getByRole('button', { name: 'Generate configuration' }).click();
  await expect(mcp.getByLabel('MCP configuration')).toContainText('"mcpServers"');
  expect(operations.at(-1)).toEqual({ operation: 'mcp_config', include_runs: true });
  await expect(page.getByRole('link', { name: 'Workspace', exact: true })).toHaveCount(0);
});

test('unattended settings guide checks Windows, macOS FileVault, and Linux display managers', async ({ page }) => {
  await page.addInitScript(() => {
    let value: any;
    Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell: true }; } });
  });
  let unattended: any = {
    platform: 'windows',
    ready: false,
    autostart: { state: 'action_needed', recovery_task: false },
    autologin: { state: 'action_needed', current_user: 'fliaping', blocker: 'passwordless', manager: 'windows' },
    sleep: { state: 'action_needed', minutes: 30 },
    actions: ['open_autologon_download', 'open_autologin_settings', 'open_sleep_settings', 'open_lock_settings', 'configure_recovery'],
    commands: { sleep: 'powercfg /change standby-timeout-ac 0' },
  };
  const actions: string[] = [];
  await page.route('**/api/shell', route => {
    const body = route.request().postDataJSON();
    if (body.operation === 'status') return route.fulfill({ json: { autostart: unattended.autostart.state === 'ready', version: '1.2.2', platform: unattended.platform } });
    if (body.operation === 'autostart') {
      unattended = { ...unattended, autostart: { state: body.enabled ? 'ready' : 'action_needed', recovery_task: false } };
      return route.fulfill({ json: { autostart: body.enabled, version: '1.2.2', platform: unattended.platform } });
    }
    if (body.operation === 'unattended_status') return route.fulfill({ json: unattended });
    if (body.operation === 'unattended_action') {
      actions.push(body.action);
      return route.fulfill({ json: unattended });
    }
    return route.fulfill({ json: {} });
  });

  await ready(page, '/app/settings');
  const card = page.getByRole('region', { name: 'Unattended access (recover after reboot)', exact: true });
  await expect(card).toContainText('Needs setup');
  await expect(card).toContainText('Windows Hello passwordless sign-in');
  await expect(card).toContainText('sleeps after 30 min on AC power');
  await expect(card.getByLabel('Prevent sleep command')).toContainText('powercfg /change standby-timeout-ac 0');
  await card.getByRole('button', { name: 'Open Microsoft Autologon' }).click();
  await card.getByRole('button', { name: 'Enable now' }).click();
  await expect.poll(() => actions).toEqual(['open_autologon_download']);
  await expect(card).toContainText('Enabled. CraniBox starts automatically');
  await expect(card.getByRole('button', { name: /Virtual display driver/i })).toHaveCount(0);

  // Windows Service mode marks unattended access ready without requiring OS auto-login or RDP.
  unattended = {
    platform: 'windows',
    ready: true,
    autostart: { state: 'ready', recovery_task: true },
    autologin: { state: 'ready', current_user: 'fliaping', manager: 'windows_service' },
    sleep: { state: 'ready', minutes: 0 },
    actions: ['open_sleep_settings', 'open_lock_settings'],
    commands: { sleep: 'powercfg /change standby-timeout-ac 0' },
  };
  await card.getByRole('button', { name: 'Check again' }).click();
  await expect(card).toContainText('Managed by the CraniBox Windows Service');
  await expect(card.getByRole('button', { name: 'Open Microsoft Autologon' })).toHaveCount(0);

  // macOS FileVault blocker surfaces the FileVault settings action.
  unattended = {
    platform: 'macos',
    ready: false,
    autostart: { state: 'ready' },
    autologin: { state: 'blocked', current_user: 'fliaping', blocker: 'filevault', manager: 'macos' },
    sleep: { state: 'ready', minutes: 0, autorestart_after_power_loss: false },
    actions: ['open_autologin_settings', 'open_filevault_settings', 'open_sleep_settings', 'open_lock_settings'],
    commands: { sleep: 'sudo pmset -c sleep 0 autorestart 1' },
  };
  await card.getByRole('button', { name: 'Check again' }).click();
  await expect(card).toContainText('Blocked');
  await expect(card).toContainText('FileVault is enabled');
  await card.getByRole('button', { name: 'Open FileVault settings' }).click();
  await expect.poll(() => actions.at(-1)).toBe('open_filevault_settings');

  // Linux SDDM shows a copyable snippet when automatic login is not yet configured.
  unattended = {
    platform: 'linux',
    ready: false,
    autostart: { state: 'ready' },
    autologin: { state: 'action_needed', current_user: 'fliaping', manager: 'sddm', session: 'plasma' },
    sleep: { state: 'ready', minutes: 0 },
    actions: ['open_autologin_settings', 'open_sleep_settings'],
    commands: {
      autologin: "sudo mkdir -p /etc/sddm.conf.d && printf '[Autologin]\\nUser=%s\\nSession=plasma\\n' \"$USER\" | sudo tee /etc/sddm.conf.d/cranibox-autologin.conf",
      sleep: 'sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target',
    },
  };
  await card.getByRole('button', { name: 'Check again' }).click();
  await expect(card).toContainText('KDE System Settings → Login Screen (SDDM)');
  await expect(card.getByLabel('Automatic login command')).toContainText('/etc/sddm.conf.d/cranibox-autologin.conf');
  await expect(card.getByLabel('Prevent sleep command')).toHaveCount(0);
});

test('language setting supports system, Chinese and English and notifies the desktop tray', async ({ page }) => {
  await page.addInitScript(() => {
    let value: any;
    Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell: true }; } });
  });
  const shellOps: any[] = [];
  await page.route('**/api/shell', route => {
    const body = route.request().postDataJSON();
    shellOps.push(body);
    if (body.operation === 'status') return route.fulfill({ json: { autostart: true, version: '1.2.2', platform: 'macos' } });
    return route.fulfill({ json: {} });
  });
  await ready(page, '/app/settings');
  const select = page.getByRole('combobox', { name: 'Language' });
  await expect(select.locator('option')).toHaveText(['System', '简体中文', 'English']);
  await select.selectOption('zh-cn');
  await expect.poll(() => shellOps.some(op => op.operation === 'set_language' && op.language === 'zh-cn')).toBe(true);
});

for (const embedded of [true, false]) {
  test(`Computer Use explains the ${embedded ? 'Cranibox' : 'CuaDriver'} permission owner and restart`, async ({ page }) => {
    await page.addInitScript(() => {
      let value: unknown;
      Object.defineProperty(window, 'workspaceWeb', { configurable: true, get: () => value, set: next => { value = { ...next, edition: 'node', shell: true }; } });
    });
    const operations: string[] = [];
    await page.route('**/api/shell', route => {
      operations.push(route.request().postDataJSON().operation);
      return route.fulfill({ json: {} });
    });
    await page.route('**/api/v1/app/capabilities', route => route.fulfill({ json: {
      ...capabilities, items: capabilities.items.map(item => item.id === 'computer' ? {
        ...item, provider: { ...item.provider, kind: embedded ? 'cua-embedded' : 'cua', installed: true, running: true },
      } : item),
    } }));
    await ready(page, '/app/this');
    const computer = page.getByRole('region', { name: 'Computer Use', exact: true });
    if (!embedded) {
      await expect(computer).toContainText('for the provider app CuaDriver');
      await expect(computer.getByRole('button', { name: 'Restart Cranibox', exact: true })).toHaveCount(0);
      return;
    }
    await expect(computer).toContainText('for Cranibox');
    await expect(computer).toContainText('closing the window keeps it running in the menu bar');
    await computer.getByRole('button', { name: 'Restart Cranibox', exact: true }).click();
    const confirmation = page.getByRole('dialog', { name: 'Restart Cranibox?' });
    await expect(confirmation).toContainText('temporarily disconnects');
    await confirmation.getByRole('button', { name: 'Cancel', exact: true }).click();
    expect(operations).not.toContain('restart');
    await computer.getByRole('button', { name: 'Restart Cranibox', exact: true }).click();
    await confirmation.getByRole('button', { name: 'Restart Cranibox', exact: true }).click();
    await expect.poll(() => operations.filter(operation => operation === 'restart')).toEqual(['restart']);
  });
}

test('the command palette finds devices, pages and actions from the keyboard', async ({ page }) => {
  await ready(page, '/app/home');
  await page.keyboard.press('Control+k');
  const palette = page.getByRole('dialog', { name: 'Search and jump' });
  const search = palette.getByRole('combobox');
  await expect(search).toBeFocused();
  // Offline devices can be opened but offer no actions.
  await search.fill('studio');
  await expect(palette.getByRole('option')).toHaveText([/Studio.*Offline/]);
  await search.fill('home server desktop');
  await expect(palette.getByRole('option')).toHaveText(['Connect to the desktop of Home server']);
  await search.fill('network');
  await expect(palette.getByRole('option', { name: 'Settings › Network' })).toHaveAttribute('aria-selected', 'true');
  await page.keyboard.press('Enter');
  await expect(palette).toHaveCount(0);
  await expect(page).toHaveURL(/#\/nodes$/);
  // The sidebar button opens the same palette, and Escape closes it.
  await page.getByRole('button', { name: /Search or jump to/ }).click();
  await expect(search).toBeFocused();
  await search.fill('home server terminal');
  await expect(palette.getByRole('option')).toHaveText(['Open a terminal on Home server']);
  await page.keyboard.press('Escape');
  await expect(palette).toHaveCount(0);
  await expect(page).toHaveURL(/#\/nodes$/);
});


test('can rename a device from the list and the device page', async ({ page }) => {
  const shots = process.env.CRANIBOX_RENAME_SCREENSHOTS;
  const openRename = async (current: string) => {
    await page.getByRole('button', { name: 'Rename ' + current }).first().click();
    return page.getByRole('dialog', { name: 'Rename device' });
  };
  const saveAs = async (current: string, next: string) => {
    const dialog = await openRename(current);
    await dialog.getByRole('textbox').fill(next);
    await dialog.getByRole('button', { name: 'Save', exact: true }).click();
    await expect(dialog).toHaveCount(0);
  };
  await ready(page, '/app/devices');
  try {
    const server = page.getByRole('region', { name: 'Home server', exact: true });
    await server.getByRole('button', { name: 'Rename Home server' }).click();
    const dialog = page.getByRole('dialog', { name: 'Rename device' });
    await expect(dialog).toContainText('A name you give this device');
    if (shots) await page.screenshot({ path: shots + '/rename-dialog.png', fullPage: true });
    const field = dialog.getByRole('textbox');
    await expect(field).toHaveValue('Home server');
    await field.fill('Studio');
    await expect(dialog).toContainText('Another device is already named');
    if (shots) await page.screenshot({ path: shots + '/rename-duplicate-warning.png', fullPage: true });
    await field.fill('Office NAS');
    await dialog.getByRole('button', { name: 'Save', exact: true }).click();
    await expect(dialog).toHaveCount(0);
    await expect(page.getByRole('region', { name: 'Office NAS', exact: true })).toBeVisible();
    await expect(page.getByRole('status').filter({ hasText: 'Renamed this device to' })).toBeVisible();
    if (shots) await page.screenshot({ path: shots + '/devices-renamed.png', fullPage: true });
    await page.getByRole('region', { name: 'Office NAS', exact: true }).getByRole('link', { name: 'Open Office NAS' }).click();
    await expect(page.locator('main h1')).toContainText('Office NAS');
    await page.getByRole('button', { name: 'Rename Office NAS' }).click();
    if (shots) await page.screenshot({ path: shots + '/device-page-rename.png', fullPage: true });
    await page.getByRole('dialog', { name: 'Rename device' }).getByRole('button', { name: 'Cancel', exact: true }).click();
  } finally {
    // Restore the fixture name so later tests still find "Home server".
    if (await page.getByRole('dialog', { name: 'Rename device' }).count()) {
      await page.getByRole('dialog', { name: 'Rename device' }).getByRole('button', { name: 'Cancel', exact: true }).click();
    }
    const renamed = await page.getByRole('region', { name: 'Office NAS', exact: true }).count()
      || (await page.locator('main h1').textContent() || '').includes('Office NAS');
    if (renamed) {
      if (page.url().includes('/app/device/')) await page.goto('/#/app/devices');
      await saveAs('Office NAS', 'Home server');
    }
    await expect(page.getByRole('region', { name: 'Home server', exact: true })).toBeVisible();
  }
});

for (const path of ['/app/home', '/app/devices', '/app/setup?step=permissions', '/app/this']) {
  test('macOS permissions update individually without prompting on reload ' + path, async ({ page }) => {
    let screen = 'denied', control = 'denied', checks = 0;
    const requests: string[] = [];
    await page.route('**/api/v1/app/capabilities', route => {
      checks++;
      return route.fulfill({ json: { platform: 'macos', items: ['desktop', 'computer'].map(id => ({
        id, provider: { kind: id === 'desktop' ? 'tailremote' : 'cua-embedded', installed: true, running: true },
        permissions: [{ id: 'screen_recording', state: screen }, { id: 'accessibility', state: control }],
        sharing: { enabled: true }, actions: ['request_permissions', 'reset_permissions']
      })) } });
    });
    await page.route('**/api/v1/app/capabilities/*/*', route => {
      requests.push(route.request().url());
      return route.fulfill({ json: {} });
    });
    await ready(page, path);
    const home = path === '/app/home' || path === '/app/devices';
    const prompts = page.locator(home ? '.cx-perm-banner button' : '.cx-perm-row');
    await expect(prompts).toHaveCount(2);
    screen = 'granted';
    await expect(prompts).toHaveCount(1);
    await expect(prompts).toContainText('Accessibility');
    control = 'unknown';
    await page.evaluate(() => window.dispatchEvent(new Event('focus')));
    await expect(prompts).toHaveCount(0);
    control = 'restart_required';
    await page.evaluate(() => window.dispatchEvent(new Event('focus')));
    await expect(page.getByText(/Restart Cranibox to apply/)).toBeVisible();
    await expect(prompts).toHaveCount(0);
    control = 'granted';
    await page.evaluate(() => window.dispatchEvent(new Event('focus')));
    await expect(page.locator('.cx-perm-banner, .cx-setup-perm-card, .cx-perm-list')).toHaveCount(0);
    await expect(page.getByText(/Restart Cranibox to apply/)).toHaveCount(0);
    const before = checks;
    await page.reload();
    await expect.poll(() => checks).toBeGreaterThan(before);
    await expect(prompts).toHaveCount(0);
    expect(requests).toEqual([]);
  });
}
