import { api } from './api.js';
import { applyDomI18n, t } from './i18n.js';

const size = (width, height) => width + ' × ' + height;
let displayModeVersion = 0;

export function getDisplayModeVersion() {
  return displayModeVersion;
}

function bumpDisplayModeVersion() {
  displayModeVersion++;
}

export function viewerScreenSize() {
  const doc = typeof document !== 'undefined' ? document : null;
  const fsEl = doc?.fullscreenElement || null;
  const win = typeof window !== 'undefined' ? window : null;
  const isFullscreen =
    Boolean(fsEl) ||
    (typeof win?.matchMedia === 'function' &&
      win.matchMedia('(display-mode: fullscreen)').matches &&
      win.outerHeight > 0 &&
      Math.abs(win.outerHeight - win.innerHeight) <= 2);
  if (isFullscreen) {
    const stageRect = doc?.getElementById('stage')?.getBoundingClientRect?.();
    const rect = stageRect?.width > 0 && stageRect?.height > 0 ? stageRect : fsEl?.getBoundingClientRect?.();
    if (rect?.width > 0 && rect?.height > 0) {
      return { width: Math.round(rect.width), height: Math.round(rect.height) };
    }
    if (win?.innerWidth > 0 && win?.innerHeight > 0) {
      return { width: Math.round(win.innerWidth), height: Math.round(win.innerHeight) };
    }
  }
  return { width: Math.round(screen.width), height: Math.round(screen.height) };
}

export function viewerMatchTarget(platform, { hiDPI } = {}) {
  const { width, height } = viewerScreenSize();
  const dpr = Math.max(1, (typeof window !== 'undefined' ? window.devicePixelRatio : 1) || 1);
  if (platform === 'windows') {
    return { width: Math.round(width * dpr), height: Math.round(height * dpr), hiDPI: false };
  }
  return { width, height, hiDPI: hiDPI ?? dpr >= 1.5 };
}

export function displayModeControls(content, id, onChange, initialHost) {
  const box = document.getElementById('displayMode').content.firstElementChild.cloneNode(true);
  applyDomI18n(box);
  content.append(box);
  const scaleButtons = Array.from(box.querySelectorAll('[data-scale]'));
  const note = box.querySelector('[data-scale-note]');
  const match = box.querySelector('[data-match]');
  const restore = box.querySelector('[data-restore]');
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
  const target = (hiDPI = matchScale() === '2') => viewerMatchTarget('macos', { hiDPI });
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
        const next = await api(route, 'POST', target());
        if (!active()) return;
        location.assign('/display/' + encodeURIComponent(next.id));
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
  const message = box.querySelector('[data-message]');
  const base = '/api/displays/' + encodeURIComponent(display.id);
  const sizeKey = (w,h) => w + ' × ' + h;
  const target = () => {
    const { width, height } = viewerMatchTarget('windows');
    return [width, height];
  };
  const controller = new AbortController();
  const active = () => !controller.signal.aborted && box.isConnected;
  const winModesCache = windowsDisplayModes._cache || (windowsDisplayModes._cache = new Map());
  let busy = false;
  let availableModes = Array.isArray(display.modes)
    ? display.modes
    : (winModesCache.get(display.id) ?? null);
  function render() {
    const [w,h] = target();
    const matched = w === display.pixelWidth && h === display.pixelHeight;
    const modes = Array.isArray(display.modes) ? display.modes : availableModes;
    match.hidden = !matched && (!Array.isArray(modes) || !modes.some((m) => m.width === w && m.height === h));
    match.textContent = matched
      ? t('mode.matchedSize', { size: sizeKey(w, h) })
      : t('mode.matchSize', { size: sizeKey(w, h) });
    match.disabled = matched;
    restore.hidden = !display.canRestore;
    select.value = sizeKey(display.pixelWidth,display.pixelHeight);
  }
  async function apply(body) {
    if (!active() || busy) return;
    bumpDisplayModeVersion();
    busy = box.disabled = true;
    message.hidden = true;
    try {
      display = await api(base + '/mode','POST',{...body,sessionID:sessionID()});
      bumpDisplayModeVersion();
      if (active()) render();
      await onChange(display,true);
    } catch (err) {
      if (!active()) return;
      render();
      message.textContent = err.message;
      message.hidden = false;
    } finally { busy = box.disabled = false; }
  }
  match.onclick = () => {
    const [width,height] = target();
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
  api(base + '/modes').then(modes => {
    if (!active()) return;
    if (Array.isArray(modes)) {
      availableModes = modes;
      winModesCache.set(display.id, modes);
      populateOptions(modes);
    }
    render();
  }).catch(err => { if (!active()) return; message.textContent=err.message; message.hidden=false;});
  window.addEventListener('resize', render, {signal:controller.signal});
  document.addEventListener('fullscreenchange', render, {signal:controller.signal});
  return () => controller.abort();
}
