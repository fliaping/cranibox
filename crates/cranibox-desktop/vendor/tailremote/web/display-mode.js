import { api, resolveUrl } from './api.js';
import { applyDomI18n, t } from './i18n.js';

const size = (width, height) => width + ' × ' + height;
let displayModeVersion = 0;

export function getDisplayModeVersion() {
  return displayModeVersion;
}

function bumpDisplayModeVersion() {
  displayModeVersion++;
}

function screenOrientation(scr, win) {
  const type = scr?.orientation?.type;
  if (typeof type === 'string') {
    if (type.startsWith('landscape')) return 'landscape';
    if (type.startsWith('portrait')) return 'portrait';
  }
  if (typeof win?.orientation === 'number' && Number.isFinite(win.orientation)) {
    const angle = Math.abs(win.orientation) % 180;
    if (angle === 90) return 'landscape';
    if (angle === 0) return 'portrait';
  }
  return null;
}

export function viewerScreenSize() {
  const doc = typeof document !== 'undefined' ? document : null;
  const fsEl = doc?.fullscreenElement || null;
  const win = typeof window !== 'undefined' ? window : null;
  const nav = win?.navigator ?? (typeof navigator !== 'undefined' ? navigator : null);
  const matches = (query) =>
    typeof win?.matchMedia === 'function' && Boolean(win.matchMedia(query)?.matches);
  const isFullscreen =
    Boolean(fsEl) ||
    (matches('(display-mode: fullscreen)') &&
      win.outerHeight > 0 &&
      Math.abs(win.outerHeight - win.innerHeight) <= 2);
  const isTouchStandalone =
    Boolean(nav?.standalone) ||
    (matches('(display-mode: standalone)') && matches('(pointer: coarse)'));
  if (isFullscreen || isTouchStandalone) {
    const stageRect = doc?.getElementById('stage')?.getBoundingClientRect?.();
    const rect = stageRect?.width > 0 && stageRect?.height > 0 ? stageRect : fsEl?.getBoundingClientRect?.();
    if (rect?.width > 0 && rect?.height > 0) {
      return { width: Math.round(rect.width), height: Math.round(rect.height) };
    }
    if (win?.innerWidth > 0 && win?.innerHeight > 0) {
      return { width: Math.round(win.innerWidth), height: Math.round(win.innerHeight) };
    }
  }
  const scr = typeof screen !== 'undefined' ? screen : null;
  let width = Math.round(scr?.width || 0);
  let height = Math.round(scr?.height || 0);
  const orientation = screenOrientation(scr, win);
  if ((orientation === 'landscape' && width < height) || (orientation === 'portrait' && width > height)) {
    [width, height] = [height, width];
  }
  return { width, height };
}

export function normalizeMacVirtualTarget({ width, height, hiDPI }) {
  const limit = hiDPI ? 4096 : 8192;
  if (!(width >= 1 && height >= 1 && width <= limit && height <= limit)) {
    return { width, height, hiDPI };
  }
  const minWidth = 640;
  const minHeight = 600;
  if (width >= minWidth && height >= minHeight) {
    return { width, height, hiDPI };
  }
  const scale = Math.max(minWidth / width, minHeight / height);
  const scaledW = Math.max(minWidth, Math.round((width * scale) / 2) * 2);
  const scaledH = Math.max(minHeight, Math.round((height * scale) / 2) * 2);
  if (scaledW > limit || scaledH > limit) {
    return { width, height, hiDPI };
  }
  return { width: scaledW, height: scaledH, hiDPI };
}

function normalizePixelTarget({ width, height }) {
  if (!(Number.isFinite(width) && Number.isFinite(height) && width >= 1 && height >= 1 && width <= 32768 && height <= 32768)) {
    return { width, height, hiDPI: false };
  }
  const scale = Math.min(8192 / Math.max(width, height), Math.max(1, 640 / width, 480 / height));
  return {
    width: Math.max(640, Math.round(width * scale)) & ~1,
    height: Math.max(480, Math.round(height * scale)) & ~1,
    hiDPI: false,
  };
}

export function viewerMatchTarget(platform, { hiDPI, virtual = false } = {}) {
  let { width, height } = viewerScreenSize();
  // A detached CraniBox viewer may occupy only part of a Retina screen.
  if (virtual && typeof window !== 'undefined' && window.innerWidth > 0 && window.innerHeight > 0) {
    width = Math.round(window.innerWidth);
    height = Math.round(window.innerHeight);
  }
  const dpr = Math.max(1, (typeof window !== 'undefined' ? window.devicePixelRatio : 1) || 1);
  if (platform === 'windows') {
    const target = { width: Math.round(width * dpr), height: Math.round(height * dpr), hiDPI: false };
    return virtual ? normalizePixelTarget(target) : target;
  }
  const target = { width, height, hiDPI: hiDPI ?? dpr >= 1.5 };
  if (!virtual) return target;
  const factor = Math.min(1, (target.hiDPI ? 4096 : 8192) / Math.max(width, height));
  return normalizeMacVirtualTarget({ ...target, width: Math.round(width * factor), height: Math.round(height * factor) });
}

// VirtualBackend negotiates pixels only. Doubling the mode on a Retina
// viewer would halve the apparent size of KDE controls at output scale 1.
export function virtualTarget(host) {
  if (host.platform === 'linux' && host.kwinVirtual) {
    return normalizePixelTarget({ width: window.innerWidth, height: window.innerHeight });
  }
  return viewerMatchTarget(host.platform, { virtual: true });
}

// A virtual output belongs to the host. Only resize a live, exclusive stream.
// Coalesce drag events and recheck ownership after each asynchronous request.
export function virtualResizeController({ current, changed, failed, request = api, delay = 650 }) {
  let timer, running = false, queued = false;
  async function update() {
    if (running) { queued = true; return; }
    const ctx = current();
    if (!ctx) return;
    const { id, sessionID, generation } = ctx;
    const valid = () => {
      const now = current();
      return now?.sessionID === sessionID && now.id === id && now.generation === generation;
    };
    running = true;
    try {
      const state = await request('/api/status');
      if (!valid() || state.connections !== 1 || state.sessionLocked || state.sessionDisconnected ||
          (state.virtualDisplayModes ?? state.displayModes) === false) return;
      const row = state.displays.find(d => d.id === id && (d.isVirtual || d.resizeOnOffer));
      if (!row || (state.sessions?.length && !state.sessions.some(s => s.id === sessionID))) return;
      const target = virtualTarget(state);
      const win = state.platform === 'windows';
      const w = win ? row.pixelWidth || row.width : row.width;
      const h = win ? row.pixelHeight || row.height : row.height;
      if (w === target.width && h === target.height && (!win && row.pixelWidth > row.width) === target.hiDPI) return;
      if (row.resizeOnOffer) {
        // KWin can renegotiate the PipeWire format without replacing the peer
        // connection. Leave the existing picture in place until it confirms.
        const updated = { ...row, width: target.width, height: target.height,
          pixelWidth: target.width, pixelHeight: target.height };
        const maxSize = resolveOfferMaxSize(ctx.touchViewer, updated, ctx.dataSaver);
        const result = await request('/api/sessions/' + encodeURIComponent(sessionID) + '/stream', 'POST', {
          desktopWidth: target.width, desktopHeight: target.height,
          ...(maxSize ? { updateMaxSize: true, ...maxSize } : {}),
        });
        if (valid() && result.desktopResized) changed(updated, { target, maxSize });
        return;
      }
      const result = await request('/api/displays/' + encodeURIComponent(id) + '/mode', 'POST',
        { ...target, sessionID, autoResize: true });
      if (valid() && result.isVirtual) changed(result);
    } catch (error) {
      if (valid()) failed(error);
    } finally {
      running = false;
      if (queued) { queued = false; schedule(); }
    }
  }
  function schedule() {
    clearTimeout(timer);
    if (current()) timer = setTimeout(update, delay);
  }
  return schedule;
}

export function virtualDisplayBlocker(host) {
  if (host.virtualDisplays === false) return host.platform === 'linux' ? 'conn.waylandRequired' : 'conn.noDisplay';
  if (host.platform === 'windows') {
    if (host.virtualDisplayDriverDisabled) return 'conn.driverDisabled';
    if (host.virtualDisplayDriverInstalled === false) return 'conn.driverMissing';
  }
  return null;
}

// Only one creation per viewer. The host rechecks ifEmpty under its display
// mutation lock so a concurrent viewer cannot replace the first one's mode.
let pendingVirtual;
export function createVirtualDisplay(host, ifEmpty = false) {
  if (pendingVirtual) return pendingVirtual;
  const target = virtualTarget(host);
  pendingVirtual = api('/api/displays', 'POST', { ...target, ifEmpty })
    .finally(() => { pendingVirtual = null; });
  return pendingVirtual;
}

export function resolveOfferMaxSize(touchViewer, display = null, dataSaver = false) {
  if (touchViewer) {
    const longCap = dataSaver ? 1920 : 3840;
    const shortCap = dataSaver ? 1080 : 2160;
    const hostW = Number(display?.pixelWidth ?? display?.width) || 0;
    const hostH = Number(display?.pixelHeight ?? display?.height) || 0;
    const hostPortrait = hostW > 0 && hostH > 0 && hostH > hostW;
    return hostPortrait
      ? { maxWidth: shortCap, maxHeight: longCap }
      : { maxWidth: longCap, maxHeight: shortCap };
  }
  const scr = typeof screen !== 'undefined' ? screen : null;
  const win = typeof window !== 'undefined' ? window : null;
  const dpr = dataSaver ? 1 : win?.devicePixelRatio || 1;
  const cssW = Math.max(scr?.width || 0, win?.innerWidth || 0);
  const cssH = Math.max(scr?.height || 0, win?.innerHeight || 0);
  const hostW = Number(display?.pixelWidth ?? display?.width) || 0;
  const hostH = Number(display?.pixelHeight ?? display?.height) || 0;
  const portrait = hostW > 0 && hostH > hostW;
  const widthCap = portrait ? 1080 : 1920;
  const heightCap = portrait ? 1920 : 1080;
  const rawW = Math.floor(Math.round(cssW * dpr) / 2) * 2;
  const rawH = Math.floor(Math.round(cssH * dpr) / 2) * 2;
  return Number.isFinite(rawW) && Number.isFinite(rawH) && rawW >= 320 && rawH >= 320
    ? { maxWidth: dataSaver ? Math.min(rawW, widthCap) : rawW,
        maxHeight: dataSaver ? Math.min(rawH, heightCap) : rawH }
    : null;
}

export function sameOfferMaxSize(a, b) {
  if (!a && !b) return true;
  if (!a || !b) return false;
  return a.maxWidth === b.maxWidth && a.maxHeight === b.maxHeight;
}

export function displayModeControls(content, id, onChange, initialHost) {
  const box = document.getElementById('displayMode').content.firstElementChild.cloneNode(true);
  applyDomI18n(box);
  content.append(box);
  const scaleButtons = Array.from(box.querySelectorAll('[data-scale]'));
  const note = box.querySelector('[data-scale-note]');
  const match = box.querySelector('[data-match]');
  const restore = box.querySelector('[data-restore]');
  const modeActions = box.querySelector('.modeActions');
  const virtual = box.querySelector('[data-virtual]');
  const message = box.querySelector('[data-message]');
  const path = '/api/displays/' + encodeURIComponent(id) + '/mode';
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  let busy = false;
  let display = initialHost?.displays?.find((item) => item.id === id);
  let hasVirtual = Boolean(initialHost?.displays?.some((item) => item.isVirtual));
  let customScale;
  let fallbackVirtual = false;
  const hostScale = () => (display && display.pixelWidth / display.width >= 1.5 ? '2' : '1');
  const matchScale = () => customScale ?? (window.devicePixelRatio >= 1.5 ? '2' : '1');
  const target = (hiDPI = matchScale() === '2', isVirtual = Boolean(display?.isVirtual)) =>
    viewerMatchTarget('macos', { hiDPI, virtual: isVirtual });
  const supportsMode = (w, h, hiDPI) =>
    display.isVirtual ||
    !Array.isArray(display.modes) ||
    display.modes.some(([mw, mh, ms]) => mw === w && mh === h && ms === (hiDPI ? 2 : 1));
  const syncScaleButtons = () => {
    const activeScale = display ? hostScale() : matchScale();
    const checkScale = Boolean(display && !display.isVirtual && Array.isArray(display.modes));
    for (const button of scaleButtons) {
      const isActive = button.dataset.scale === activeScale;
      button.setAttribute('aria-pressed', String(isActive));
      button.disabled =
        !display ||
        (checkScale && !isActive && !supportsMode(display.width, display.height, button.dataset.scale === '2'));
    }
  };

  function render() {
    const dpr = window.devicePixelRatio;
    const { width, height, hiDPI } = target();
    note.hidden = dpr === 1 || dpr === 2;
    syncScaleButtons();
    if (!display) return;
    const noPhysicalModes = !display.isVirtual && Array.isArray(display.modes) && display.modes.length === 0;
    box.hidden = noPhysicalModes;
    if (noPhysicalModes) return;
    const matched =
      display.width === width &&
      display.height === height &&
      display.pixelWidth === width * (hiDPI ? 2 : 1) &&
      display.pixelHeight === height * (hiDPI ? 2 : 1);
    const canMatch = supportsMode(width, height, hiDPI);
    if (!display.isVirtual && !canMatch) {
      match.hidden = true;
      virtual.hidden = true;
    } else {
      match.hidden = false;
      match.disabled = matched;
      match.textContent = matched
        ? t('mode.matchedSize', { size: size(width, height) })
        : t('mode.matchSize', { size: size(width, height) });
      match.title = display.isVirtual
        ? t('mode.matchVirtualTitle')
        : t('mode.matchPhysicalTitle');
      virtual.hidden = display.isVirtual || !fallbackVirtual;
    }
    restore.hidden = !display.canRestore;
    if (modeActions) modeActions.hidden = match.hidden && restore.hidden;
  }

  function report(text) {
    message.textContent = text;
    message.hidden = !text;
  }
  async function refresh() {
    if (!active() || busy) return;
    const version = getDisplayModeVersion();
    try {
      const host = await api('/api/status');
      if (!active() || busy || version !== getDisplayModeVersion()) return;
      display = host.displays.find((item) => item.id === id);
      hasVirtual = host.displays.some((item) => item.isVirtual);
      if (!display) throw new Error(t('conn.displayGone'));
      onChange(display, false);
      render();
    } catch (error) {
      if (!active()) return;
      match.disabled = true;
      report(error.message);
    }
  }
  async function apply(action, nextScale) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    fallbackVirtual = false;
    virtual.hidden = true;
    report('');
    try {
      if (action === 'virtual') {
        const route = hasVirtual ? '/api/displays/virtual/mode' : '/api/displays';
        const next = await api(route, 'POST', target(matchScale() === '2', true));
        if (!active()) return;
        location.assign(resolveUrl('/display/' + encodeURIComponent(next.id)));
        return;
      }
      const body =
        action === 'restore'
          ? { restore: true }
          : action === 'scale'
            ? { width: display.width, height: display.height, hiDPI: nextScale === '2' }
            : target();
      display = await api(path, 'POST', body);
      bumpDisplayModeVersion();
      if (active()) {
        if (action === 'scale') customScale = nextScale;
        if (action === 'restore') customScale = undefined;
        render();
      }
      await onChange(display, true);
    } catch (error) {
      if (!active()) return;
      if (error.status === 422 && !display?.isVirtual && (action === 'match' || action === 'scale')) {
        fallbackVirtual = true;
        virtual.hidden = false;
        report('');
      } else {
        report(error.message);
        render();
      }
    } finally {
      busy = box.disabled = false;
    }
  }
  match.onclick = () => apply('match');
  restore.onclick = () => apply('restore');
  virtual.onclick = () => apply('virtual');
  for (const button of scaleButtons) {
    button.onclick = () => {
      const next = button.dataset.scale;
      if (!display || hostScale() === next) return;
      apply('scale', next);
    };
  }
  render();
  refresh();
  const { signal } = controller;
  window.addEventListener('focus', refresh, { signal });
  window.addEventListener('resize', render, { signal });
  screen?.orientation?.addEventListener?.('change', render, { signal });
  document.addEventListener('fullscreenchange', render, { signal });
  return () => controller.abort();
}
export function windowsDisplayModes(content, display, onChange, sessionID) {
  const box = document.getElementById('displayMode').content.firstElementChild.cloneNode(true);
  applyDomI18n(box);
  const field = box.querySelector('.field');
  const select = document.createElement('select');
  select.setAttribute('aria-label', t('mode.hostResolution'));
  const label = document.createElement('span');
  label.textContent = t('mode.hostResolution');
  field.replaceChildren(label, select);
  const match = box.querySelector('[data-match]');
  const restore = box.querySelector('[data-restore]');
  const modeActions = box.querySelector('.modeActions');
  const message = box.querySelector('[data-message]');
  const displayBase = () => '/api/displays/' + encodeURIComponent(display.id);
  const sizeKey = (w,h) => w + ' × ' + h;
  const target = () => {
    const { width, height } = viewerMatchTarget('windows', { virtual: Boolean(display.isVirtual) });
    return [width, height];
  };
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  const winModesCache = windowsDisplayModes._cache || (windowsDisplayModes._cache = new Map());
  let busy = false;
  let availableModes = Array.isArray(display.modes)
    ? display.modes
    : (winModesCache.get(display.id) ?? null);
  const isValidTarget = (w, h) =>
    Number.isInteger(w) && Number.isInteger(h) && w >= 1 && h >= 1 && w <= 32768 && h <= 32768;
  function render() {
    const [w,h] = target();
    const matched = w === display.pixelWidth && h === display.pixelHeight;
    const modes = Array.isArray(display.modes) ? display.modes : availableModes;
    const canMatch = (Boolean(display.isVirtual) && isValidTarget(w, h)) ||
      (Array.isArray(modes) && modes.some((m) => m.width === w && m.height === h));
    match.hidden = !matched && !canMatch;
    match.textContent = matched
      ? t('mode.matchedSize', { size: sizeKey(w, h) })
      : t('mode.matchSize', { size: sizeKey(w, h) });
    match.title = display.isVirtual ? t('mode.matchVirtualTitle') : '';
    match.disabled = matched;
    restore.hidden = !display.canRestore;
    if (modeActions) modeActions.hidden = match.hidden && restore.hidden;
    select.value = sizeKey(display.pixelWidth,display.pixelHeight);
  }
  async function apply(body) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    message.hidden = true;
    try {
      const prevId = display.id;
      display = await api(displayBase() + '/mode','POST',{...body,sessionID:sessionID()});
      bumpDisplayModeVersion();
      if (display.isVirtual) {
        winModesCache.delete(prevId);
        winModesCache.delete(display.id);
      }
      if (active()) {
        populateOptions(Array.isArray(display.modes) ? display.modes : availableModes);
        render();
      }
      await onChange(display,true);
      if ((display.isVirtual || !Array.isArray(availableModes)) && active()) {
        const version = getDisplayModeVersion();
        api(displayBase() + '/modes').then((modes) => {
          if (!active() || version !== getDisplayModeVersion() || !Array.isArray(modes)) return;
          availableModes = modes;
          winModesCache.set(display.id, modes);
          populateOptions(modes);
          render();
        }).catch(() => {});
      }
    } catch (err) {
      if (!active()) return;
      render();
      message.textContent = err.message;
      message.hidden = false;
    } finally { busy = box.disabled = false; }
  }
  match.onclick = () => {
    const [width,height] = target();
    if (!isValidTarget(width, height)) return;
    apply({width,height});
  };
  restore.onclick = () => apply({restore:true});
  select.onchange = () => {
    const option = select.selectedOptions[0];
    if (!option) return;
    apply({width:Number(option.dataset.width),height:Number(option.dataset.height)});
  };
  const populateOptions = (modes) => {
    const list = Array.isArray(modes) ? modes.slice() : [];
    if (!list.some((m) => m.width === display.pixelWidth && m.height === display.pixelHeight)) {
      list.unshift({ width: display.pixelWidth, height: display.pixelHeight });
    }
    const options = list.map(({width,height}) => {
      const option = new Option(sizeKey(width,height));
      Object.assign(option.dataset,{width,height});
      return option;
    });
    if (options.length) select.replaceChildren(...options);
  };
  if (Array.isArray(availableModes) && availableModes.length) {
    populateOptions(availableModes);
  } else {
    const currentOption = new Option(sizeKey(display.pixelWidth, display.pixelHeight));
    Object.assign(currentOption.dataset, { width: display.pixelWidth, height: display.pixelHeight });
    select.append(currentOption);
  }
  content.append(box);
  render();
  const initVersion = getDisplayModeVersion();
  api(displayBase() + '/modes').then(modes => {
    if (!active() || initVersion !== getDisplayModeVersion()) return;
    if (Array.isArray(modes)) {
      availableModes = modes;
      winModesCache.set(display.id, modes);
      populateOptions(modes);
    }
    render();
  }).catch(err => { if (!active() || initVersion !== getDisplayModeVersion()) return; message.textContent=err.message; message.hidden=false;});
  window.addEventListener('resize', render, {signal:controller.signal});
  screen?.orientation?.addEventListener?.('change', render, {signal:controller.signal});
  document.addEventListener('fullscreenchange', render, {signal:controller.signal});
  return () => controller.abort();
}
