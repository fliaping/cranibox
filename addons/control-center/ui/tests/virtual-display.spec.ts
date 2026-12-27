import { readFile } from 'node:fs/promises';
import { expect, test, type Page } from '@playwright/test';
import { fileURLToPath } from 'node:url';

const root = new URL('../../../../crates/cranibox-desktop/vendor/tailremote/web/', import.meta.url);
const base = 'http://127.0.0.1:12345/cranibox-app-test-page/';
const virtual = { id: 'virtual', name: 'Virtual', width: 1024, height: 768, pixelWidth: 1024, pixelHeight: 768, isVirtual: true };

test.use({ viewport: { width: 1200, height: 750 }, deviceScaleFactor: 2, locale: 'en-US' });

async function viewer(page: Page, status: Record<string, unknown>, race = false) {
  const changes: unknown[] = [];
  const errors: string[] = [];
  page.on('pageerror', error => errors.push(error.message));
  await page.route(base + '**', async route => {
    const path = route.request().url().slice(base.length);
    if (!path) {
      const html = await readFile(new URL('index.html', root), 'utf8');
      return route.fulfill({ contentType: 'text/html', body: html.replace('<head>', '<head><base href="' + base + '">') });
    }
    if (path === 'api/status' && status.timeoutOnce) { status.timeoutOnce = false; return route.fulfill({ status: 504, body: 'deadline has elapsed' }); }
    if (path === 'api/status') return route.fulfill({ json: {
      name: 'Test', platform: 'macos', screenRecording: true, virtualDisplays: true,
      displays: [], connections: 0, codecs: ['H264'], ...status,
    } });
    if (path.startsWith('api/displays')) {
      changes.push(route.request().postDataJSON());
      if (race) {
        status.displays = [virtual];
        return route.fulfill({ status: 409, json: { error: 'Display in use' } });
      }
      return route.fulfill({ json: virtual });
    }
    if (path === 'api/offer' && status.holdOffer) return route.fallback();
    if (path.startsWith('api/')) return route.fulfill({ status: 400, json: { error: 'No media in fixture' } });
    await route.fulfill({ path: fileURLToPath(new URL(path || 'index.html', root)) });
  });
  await page.goto(base);
  return { changes, errors };
}

for (const platform of ['macos', 'windows', 'linux']) {
  test(platform + ' creates one display for the viewer window before making an offer', async ({ page }) => {
    const { changes, errors } = await viewer(page, { platform, virtualDisplayDriverInstalled: true });
    await expect(page).toHaveURL(base + 'display/virtual');
    expect(changes).toEqual([platform === 'windows'
      ? { width: 2400, height: 1500, hiDPI: false, ifEmpty: true }
      : { width: 1200, height: 750, hiDPI: true, ifEmpty: true }]);
    expect(errors).toEqual([]);
  });
}

for (const [reason, status, message] of [
  ['driver missing', { platform: 'windows', virtualDisplayDriverInstalled: false }, /MttVDD/],
  ['driver disabled', { platform: 'windows', virtualDisplayDriverDisabled: true }, /Device Manager/],
  ['disconnected RDP', { platform: 'windows', sessionDisconnected: true }, /RDP/],
  ['legacy WinDisc', { platform: 'windows', displays: [{ id: 'WinDisc' }] }, /RDP/],
  ['locked', { platform: 'windows', sessionLocked: true }, /locked/],
  ['unsupported compositor', { platform: 'linux', virtualDisplays: false }, /Wayland/],
  ['capture denied', { screenRecording: false }, /Screen Recording/i],
] as const) {
  test('does not create a display when ' + reason, async ({ page }) => {
    const { changes, errors } = await viewer(page, status);
    await expect(page.locator('#connectionTitle')).toHaveText(message);
    expect(changes).toEqual([]);
    expect(errors).toEqual([]);
  });
}

for (const race of [false, true]) {
  test('respects another viewer’s display' + (race ? ' after concurrent creation' : ''), async ({ page }) => {
    const { changes, errors } = await viewer(page, race ? {} : { displays: [virtual], connections: 1 }, race);
    await expect(page).toHaveURL(base + 'display/virtual');
    expect(changes).toHaveLength(race ? 1 : 0);
    expect(errors).toEqual([]);
  });
}

for (const platform of ['windows', 'macos', 'linux']) {
  test(platform + ' debounces virtual resize and stops on sharing or selection change', async ({ page }) => {
    await viewer(page, { platform, displays: [virtual], connections: 1 });
    const result = await page.evaluate(async ({ base, platform, virtual }) => {
      const { virtualResizeController } = await import(base + 'display-mode.js');
      const changes: unknown[] = [];
      let generation = 1, connections = 1, stale = false, physical = false, applied = 0;
      const schedule = virtualResizeController({
        current: () => ({id: 'virtual', sessionID: 'test', generation}), delay: 10,
        request: async (path: string, method: string, body: unknown) => {
          if (path === '/api/status') return { platform, connections, sessions: [{id:'test'}], displays: [{...virtual, isVirtual: !physical}] };
          if (stale) generation++;
          changes.push({path, method, body});
          return virtual;
        },
        changed: () => { applied++; }, failed: (e: Error) => { throw e; },
      });
      const tick = () => new Promise(resolve => setTimeout(resolve, 60));
      schedule(); schedule(); schedule(); await tick();
      connections = 2; schedule(); await tick();
      connections = 1; physical = true; schedule(); await tick();
      physical = false; stale = true; schedule(); await tick();
      return { changes, applied };
    }, {base, platform, virtual});
    const size = platform === 'windows' ? {width:2400, height:1500, hiDPI:false} : {width:1200, height:750, hiDPI:true};
    expect(result.applied).toBe(1);
    expect(result.changes).toEqual(Array(2).fill({path:'/api/displays/virtual/mode',method:'POST',body:{...size,sessionID:'test',autoResize:true}}));
  });
}

test('KWin uses the viewport in even pixels on Retina for an added output', async ({ page }) => {
  await page.setViewportSize({width: 1367, height: 769});
  const { changes } = await viewer(page, { platform: 'linux', kwinVirtual: true });
  await expect(page).toHaveURL(base + 'display/virtual');
  expect(changes).toEqual([{width: 1366, height: 768, hiDPI: false, ifEmpty: true}]);
});

test('KWin primary renegotiates once without creating or deleting a Portal display', async ({ page }) => {
  const primary = { ...virtual, id: 'Virtual-0', isVirtual: false, resizeOnOffer: true };
  const { changes } = await viewer(page, { platform: 'linux', kwinVirtual: true, displays: [primary] });
  await expect(page).toHaveURL(base + 'display/Virtual-0');
  expect(changes).toEqual([]);
  const events = await page.evaluate(async ({base, primary}) => {
    const { virtualResizeController } = await import(base + 'display-mode.js');
    const events: string[] = [];
    const state = {platform:'linux', kwinVirtual:true, connections:1, sessions:[{id:'one'}], displays:[primary]};
    const schedule = virtualResizeController({
      current: () => ({id: primary.id, sessionID:'one', generation:1}), delay:10,
      request: async (path: string) => { if (path !== '/api/status') events.push(path); return state; },
      changed: (output: {reconnectRequired: boolean}) => events.push(output.reconnectRequired ? 'connect' : 'unexpected'),
      failed: () => events.push('failed'),
    });
    const tick = () => new Promise(resolve => setTimeout(resolve, 70));
    schedule(); schedule(); await tick();
    state.connections = 2; schedule(); await tick();
    state.connections = 1;
    Object.assign(primary, {width:1200,height:750,pixelWidth:1200,pixelHeight:750});
    schedule(); await tick();
    return events;
  }, {base, primary});
  expect(events).toEqual(['connect']);
});

for (const platform of ['macos', 'windows']) {
  test(platform + ' remembers fixed mode, switches from 1:1 to follow and ignores upstream updates', async ({ page }) => {
    const { errors } = await viewer(page, { platform, displays: [virtual], connections: 1,
      update: { installing: true, available: true }, displayModes: false, virtualDisplayModes: true });
    await expect(page).toHaveURL(base + 'display/virtual');
    await expect(page.locator('#updateButton')).toHaveCount(0);
    await page.locator('#displayButton').evaluate(b => b.click());
    const follow = page.locator('.segmented button').filter({ hasText: 'Follow window' });
    const fixed = page.locator('.segmented button').filter({ hasText: 'Fixed' });
    const actual = page.locator('.segmented button').filter({ hasText: '1:1' });
    const prefs = () => page.evaluate(() => JSON.parse(localStorage.getItem('tailremote.display.virtual')!));
    await expect(follow).toHaveAttribute('aria-pressed', 'true');
    await actual.evaluate(b => b.click());
    await expect(fixed).toHaveAttribute('aria-pressed', 'true');
    expect(await prefs()).toMatchObject({ followWindow: false, view: 'actual' });
    await follow.evaluate(b => b.click());
    await expect(actual).toHaveAttribute('aria-pressed', 'false');
    expect(await prefs()).toMatchObject({ followWindow: true, view: 'fit' });
    await fixed.evaluate(b => b.click());
    expect(await prefs()).toMatchObject({ followWindow: false, view: 'fit' });
    await page.goto(base);
    await expect(page).toHaveURL(base + 'display/virtual');
    await page.locator('#displayButton').evaluate(b => b.click());
    await expect(fixed).toHaveAttribute('aria-pressed', 'true');
    expect(errors).toEqual([]);
  });
}

test('embedded viewer ignores the standalone host update frame', async ({ page }) => {
  await viewer(page, { displays: [virtual], connections: 1 });
  const result = await page.evaluate(async base => {
    const { decodeHostMessage } = await import(base + 'input-sender.js');
    // Legacy 0x16 frame with a version, no error and empty release notes.
    const bytes = [0x16, 2, 0, 5, 0, ...new TextEncoder().encode('2.5.1'), 0, 0, 0, 0];
    return [decodeHostMessage(new Uint8Array(bytes)), decodeHostMessage(new Uint8Array([0x15]))];
  }, base);
  expect(result).toEqual([null, { type: 'clipboard-rich' }]);
});


test('a status timeout followed by a disconnected Windows session recovers without creating another display', async ({ page }) => {
  const status = { platform: 'windows', timeoutOnce: true, sessionDisconnected: true, displays: [virtual], connections: 1 };
  const { changes, errors } = await viewer(page, status);
  await expect(page.locator('#connectionTitle')).toHaveText(/Retrying desktop status/);
  await expect(page.locator('#connectionTitle')).toHaveText(/session disconnected/);
  status.sessionDisconnected = false;
  await expect(page).toHaveURL(base + 'display/virtual', {timeout: 6000});
  expect(changes).toEqual([]);
  expect(errors).toEqual([]);
});

for (const state of ['locked', 'disconnected']) {
  test('a Windows channel that becomes ' + state + ' waits for the desktop before reconnecting', async ({ page }) => {
    await page.addInitScript(() => {
      const create = RTCPeerConnection.prototype.createDataChannel;
      RTCPeerConnection.prototype.createDataChannel = function(label, options) {
        const channel = create.call(this, label, options);
        if (label === 'input') (window as any).testInput = channel;
        return channel;
      };
    });
    // Hold the offer so the fixture's generic 400 cannot retire the channel
    // before the lock notification. The late response must then be ignored.
    let release!: () => void;
    const pending = new Promise<void>(resolve => { release = resolve; });
    await page.route(base + 'api/offer', async route => {
      await pending;
      await route.fulfill({ status: 409, json: { error: 'stale offer' } });
    });
    const status = { platform: 'windows', displays: [virtual], connections: 1, holdOffer: true };
    const requested = page.waitForRequest(base + 'api/offer');
    const { changes, errors } = await viewer(page, status);
    await requested;
    await page.evaluate(state => {
      const input = (window as any).testInput;
      (window as any).retiredInput = input;
      input.onmessage({ data: 'session-' + state });
    }, state);
    release();
    await expect(page.locator('#connectionTitle')).toHaveText(state === 'locked' ? /Windows is locked/ : /session disconnected/);
    await expect(page.locator('#unlockForm')).toBeHidden();
    await page.waitForFunction(() => (window as any).retiredInput !== (window as any).testInput, undefined, { timeout: 6500 });
    expect(changes).toEqual([]);
    expect(errors).toEqual([]);
  });
}

test('the dedicated console requests the locked Windows display without trying to create a monitor', async ({ page }) => {
  const requested = page.waitForRequest(base + 'api/offer');
  const { changes, errors } = await viewer(page, {
    platform: 'windows', sessionLocked: true, remoteUnlock: true, craniboxConsole: true,
    screenRecording: false, virtualDisplays: false, displays: [{ ...virtual, id: 'console', isVirtual: false }],
  });
  expect((await requested).postDataJSON()).toMatchObject({ displayID: 'console', audio: false });
  await expect(page.locator('#sound')).toBeHidden();
  expect(changes).toEqual([]);
  expect(errors).toEqual([]);
});

for (const status of [{remoteUnlock: true}, {craniboxConsole: true},
  {craniboxConsole: true, remoteUnlock: true, sessionDisconnected: true}]) {
  test('locked Windows waits without a connected service host ' + JSON.stringify(status), async ({ page }) => {
    const offers: string[] = [];
    page.on('request', r => { if (r.url() === base + 'api/offer') offers.push(r.url()); });
    await viewer(page, {platform: 'windows', sessionLocked: true, displays: [virtual], ...status});
    await expect(page.locator('#connectionTitle')).toHaveText(/locked|disconnected/i);
    expect(offers).toEqual([]);
  });
}
