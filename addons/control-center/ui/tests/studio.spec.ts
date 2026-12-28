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
  await page.getByRole('navigation', { name: 'Device sections' }).getByRole('link', { name: 'Activity' }).click();
  await expect(page.getByText('Browser sessions')).toHaveCount(0);
  terminals = true;
  await page.reload();
  await page.getByRole('navigation', { name: 'Device sections' }).getByRole('link', { name: 'Overview' }).click();
  await expect(terminal).toBeEnabled();
  await expect(reason).toHaveCount(0);
});

test('device activity groups outcomes and filters by device and capability', async ({ page }) => {
  const entries = ['browser','computer','exec'].map((capability,i) => ({ index: i+1, at: 1700000000-i,
    from: server, name: 'Home server', capability, event: 'operation', result: ['ok','refused','failed'][i],
    operation: { kind: capability + '.control', summary: 'test ' + capability, risk: 'danger' } }));
  await page.route('**/api/v1/app/access/audit**', route => {
    const params = new URL(route.request().url()).searchParams;
    expect(params.get('node')).toBe(server);
    expect(params.get('event')).toBe('operations');
    const cap = params.get('capability');
    return route.fulfill({ json: { entries: entries.filter(e => !cap || cap === e.capability), verified: true } });
  });
  await page.setViewportSize({ width: 375, height: 850 });
  await visit(page, 'device/' + server + '/activity');
  const summary = page.getByRole('region', { name: 'Operation outcomes' });
  await expect(summary).toContainText('3 records shown');
  await expect(summary).toContainText('Blocked 1');
  await page.locator('.cb-filters button').filter({ hasText: /Browser/ }).click();
  await expect(page.locator('.cx-access-log li')).toHaveCount(1);
  await expect(page.locator('.cx-access-log')).toContainText('test browser');
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
});

test('remote inventory filters launchers and ignores unknown executable names', async ({ page }) => {
  await page.route('**/api/v1/app/agents/installed?node=' + server, route => route.fulfill({
    json: { node: server, commands: ['dsh', 'gemini', 'unknown-command'] },
  }));
  await visit(page, 'agents');
  await page.getByRole('button', { name: 'Home server' }).click();
  await expect(page.locator('.cb-line')).toHaveCount(2);
  await expect(page.locator('.cb-line code')).toHaveText(['dsh', 'gemini']);
  await page.locator('.cb-line').first().getByRole('link').click();
  await expect(page.getByRole('dialog').locator('code')).toHaveText('$ dsh');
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
  await page.route('**/api/v1/app/agents/*', route => {
    if (route.request().method() === 'GET') return route.fallback();
    writes++;
    return route.fulfill({ json: {} });
  });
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

test('file sharing, resumed blocks and downloads are independent of desktop and terminal', async ({page})=>{
 const rights={read:true,write:true,manage:true,receive:true};
 let saved=false,failed=false;const blocks:number[]=[];
 const data=Buffer.alloc(600000, 43);
 const {createHash}=await import('node:crypto');const digest=createHash('sha256').update(data).digest('hex');
 await page.route('**/api/v1/app/exchange',async route=>{
   const b=route.request().postDataJSON();if (b.action==='history') return route.fulfill({json:{entries:[]}});expect(b.node).toBe(server);
   const reply=(json:unknown)=>route.fulfill({json});
   if(b.action==='policy')return reply({rights:{...rights,read:false},folder:'Downloads/CraniBox/test'});
   if(b.action==='save'){saved=b.rights.read;return reply({rights:b.rights,folder:'Downloads/CraniBox/test'});}
   if(b.action==='info')return reply({rights});
   if(b.action==='list')return reply({entries:[{name:'agent.bin',size:data.length,folder:false}]});
   if(b.action==='read'){const end=Math.min(b.offset+524288,data.length);return reply({size:data.length,data:data.subarray(b.offset,end).toString('base64'),sha256:digest,eof:end===data.length});}
   if(b.action==='begin')return reply({received:failed?524288:0});
   if(b.action==='chunk'){
    blocks.push(b.offset);expect(b.sha256).toBe(digest);
    if(b.offset&&!failed){failed=true;return route.fulfill({status:409,json:{message:'Interrupted'}});}
    const received=b.offset+Buffer.from(b.data,'base64').length;return reply({received,done:received===data.length});
   }
   return reply({});
 });
 await visit(page,'device/'+server+'/access');
 await page.getByRole('checkbox',{name:/Read/}).check();await page.getByText('Save sharing').click();await expect.poll(()=>saved).toBe(true);
 await page.getByRole('navigation',{name:'Device sections'}).getByRole('link',{name:'Files'}).click();
 await page.getByLabel('Choose files').setInputFiles({name:'local.bin',buffer:data,mimeType:'application/octet-stream'});
 await page.getByRole('button',{name:'Resume'}).click();
 await expect(page.getByText(/Completed/)).toBeVisible();expect(blocks).toEqual([0,524288,524288]);
 const download=page.waitForEvent('download');await page.getByRole('button',{name:'Download agent.bin'}).click();
 const path=await (await download).path();const {readFile}=await import('node:fs/promises');expect((await readFile(path)).equals(data)).toBe(true);
 await page.getByRole('link',{name:'Transfers'}).first().click();await expect(page.locator('main')).toContainText('local.bin');await expect(page.locator('main')).toContainText('agent.bin');
});
test('drop on a device without receive permission cannot start a transfer',async({page})=>{
 const actions:string[]=[];await page.route('**/api/v1/app/exchange',route=>{actions.push(route.request().postDataJSON().action);return route.fulfill({json:{rights:{receive:false,write:false}}});});
 await visit(page,'devices');await page.getByRole('region',{name:'Home server',exact:true}).evaluate(el=>{const dataTransfer=new DataTransfer();dataTransfer.items.add(new File(['abc'],'file.txt'));el.dispatchEvent(new DragEvent('drop',{bubbles:true,cancelable:true,dataTransfer}));});
 await expect(page.getByText('Receiving files is disabled on that device.')).toBeVisible();expect(actions).toEqual(['info']);
});

test('folder uploads preserve relative names and ZIP downloads include empty files and folders',async({page},info)=>{
  const {mkdir,readFile,writeFile}=await import('node:fs/promises');
  const {createHash}=await import('node:crypto');
  const {unzipSync}=await import('fflate');
  const dir=info.outputPath('folder');
  await mkdir(dir+'/sub',{recursive:true});
  await writeFile(dir+'/sub/empty.txt','');
  await writeFile(dir+'/sub/file.txt','file');
  const sent:string[]=[];
  await page.route('**/api/v1/app/exchange',async route=>{
    const b=route.request().postDataJSON();
    const reply=(json:unknown)=>route.fulfill({json});
    if(b.action==='info'||b.action==='policy')return reply({rights:{read:true,write:true},folder:'Downloads/CraniBox/test'});
    if(b.action==='begin')return reply({received:0});
    if(b.action==='chunk'){
      const data=Buffer.from(b.data,'base64');
      expect(createHash('sha256').update(data).digest('hex')).toEqual(b.sha256);
      sent.push(b.path);return reply({received:data.length,done:true});
    }
    if(b.action==='list')return reply({entries:!b.path?[{name:'folder',size:0,folder:true}]:b.path==='folder'?[{name:'sub',size:0,folder:true},{name:'empty',size:0,folder:true}]:b.path==='folder/sub'?[{name:'file.txt',size:4,folder:false},{name:'empty.txt',size:0,folder:false}]:[]});
    if(b.action==='read'){
      const data=Buffer.from(b.path.endsWith('empty.txt')?'':'file');
      return reply({data:data.toString('base64'),size:data.length,eof:true,sha256:createHash('sha256').update(data).digest('hex')});
    }
    return reply({});
  });
  await visit(page,'device/'+server+'/files');
  await page.getByLabel('Choose folder').setInputFiles(dir);
  await expect.poll(()=>sent.slice().sort()).toEqual(['folder/sub/empty.txt','folder/sub/file.txt']);
  const downloaded=page.waitForEvent('download');
  await page.getByRole('button',{name:'Download folder'}).click();
  const zip=unzipSync(await readFile(await (await downloaded).path()));
  expect(Buffer.from(zip['folder/sub/file.txt']).toString()).toEqual('file');
  expect(zip['folder/sub/empty.txt']).toHaveLength(0);
  expect(zip['folder/']).toBeUndefined();
  expect(zip['folder/empty/']).toHaveLength(0);
});
