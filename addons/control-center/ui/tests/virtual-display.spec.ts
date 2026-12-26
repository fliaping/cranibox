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
