export const I18N_VERSION = 'cranibox-2.6.0-1';

export const SUPPORTED_LOCALES = [
  'en',
  'zh-Hans',
  'zh-Hant',
  'ja',
  'ko',
  'de',
  'fr',
  'es',
  'pt',
];

const SUPPORTED_SET = new Set(SUPPORTED_LOCALES);
const DEFAULT_CDN_BASE = (() => {
  try {
    return new URL('./i18n', import.meta.url).pathname;
  } catch {
    return 'i18n';
  }
})();
const DEFAULT_FETCH_TIMEOUT_MS = 4000;
const STORAGE_PREFIX = 'tailremote.i18n.';

const EN_DICT = {
  "stage.aria": "Remote desktop",
  "hud.connecting": "Connecting…",
  "hud.waiting": "Waiting…",
  "hud.loss": "{pct}% loss",
  "net.slowHint": "Slow connection",
  "net.slowHintCheckRelay": "Slow connection · Check relay in Stream",
  "net.switchedH264": "Switched to H.264 for smoother playback.",
  "toast.dismiss": "Dismiss",
  "drop.downloads.title": "Downloads",
  "drop.desktop.title": "Desktop",
  "drop.clipboard.title": "Clipboard",
  "drop.default": "Default",
  "drop.copyToDesktop": "Copy to Desktop",
  "drop.copyToFolder": "Copy to {name}",
  "drop.copyToDownloads": "Copy to Downloads",
  "drop.pasteInto": "Drop to paste into {name}",
  "mouse.controls": "Mouse controls",
  "mouse.left.aria": "Left click or hold to drag",
  "mouse.mid.aria": "Middle click or hold to drag",
  "mouse.right.aria": "Right click or hold to drag",
  "keys.special": "Special keys",
  "keys.hide": "Hide keyboard",
  "conn.connecting": "Connecting to your desktop…",
  "conn.connectingTo": "Connecting to {name}…",
  "conn.authPrompt": "Enter access code to connect",
  "conn.denied": "The host denied access.",
  "conn.authPlaceholder": "Access code",
  "conn.connect": "Connect",
  "conn.badToken": "Incorrect passcode.",
  "conn.switchDirection": "Disconnect and switch",
  "conn.cancel": "Cancel",
  "conn.reconnect": "Reconnect",
  "conn.failed": "Couldn’t connect to the remote desktop.",
  "ai.copy": "Copy for AI",
  "ai.copied": "Copied · Paste to AI",
  "conn.enableDataSaver": "Enable Data Saver",
  "conn.tryH264": "Switch to H.264",
  "conn.diagIce": "Connecting to host…",
  "conn.diagNoVideo": "Connected · waiting for video…",
  "conn.diagDecode": "Connected · starting video…",
  "conn.resumeTitle": "Video paused by browser",
  "conn.resumeSub": "Tap anywhere to resume.",
  "conn.resumeButton": "Resume video",
  "conn.addVirtual": "Add virtual display",
  "conn.sameDevice": "This is your own desktop. Choose another desktop from the TailRemote menu.",
  "conn.displayGone": "This display is no longer connected.",
  "conn.needScreenPerm": "Screen Recording is not enabled on the host. On that Mac, open Cranibox → Settings → Capabilities → Remote desktop, grant Screen Recording, restart Cranibox, then click Reconnect.",
  "conn.creatingDisplay": "Creating a virtual display…",
  "conn.driverMissing": "The Windows virtual display is unavailable. Reconnect after CraniBox finishes setup.",
  "conn.driverDisabled": "Windows has disabled the virtual display.",
  "conn.waylandRequired": "No output available. This Wayland session does not support virtual displays.",
  "conn.noDisplay": "No display connected on this device.",
  "conn.desktopUnavailable": "Sign in to your Linux desktop to start streaming.",
  "conn.desktopRoot": "Sign in to your Linux desktop and run TailRemote as your regular user instead of root.",
  "conn.activeOtherTab": "This display is active in another tab.",
  "conn.noWebRTC": "This browser cannot show the remote desktop. Try another browser.",
  "conn.directionSwitched": "Control switched to the other desktop.",
  "conn.lost": "Connection lost.",
  "unlock.title": "Unlock your desktop",
  "unlock.password": "Password",
  "unlock.submit": "Unlock",
  "unlock.incorrect": "Incorrect password. Try again.",
  "unlock.limited": "Too many attempts. Try again in a minute.",
  "unlock.failed": "Could not unlock. Try again.",
  "unlock.unavailable": "Unlock this desktop on the host.",
  "conn.statusRetry": "Retrying desktop status…",
  "conn.sessionDisconnected": "Waiting for the Windows desktop. CraniBox will reconnect automatically.",
  "conn.windowsLocked": "Windows is locked. Unlock it to resume sharing.",
  "conn.sessionLocked": "The host is locked. Unlock it on the host, then reconnect.",
  "conn.reverseControl": "{name} is controlling this device. Switching will disconnect its remote desktop sessions with this device.",
  "conn.kept": "Existing connection kept.",
  "toolbar.aria": "Desktop controls",
  "toolbar.pin": "Pin toolbar",
  "toolbar.pinTitle": "Pin toolbar (keep visible)",
  "toolbar.unpinTitle": "Unpin toolbar (auto-hide)",
  "toolbar.display": "Display",
  "toolbar.displayTitle": "Display & resolution",
  "toolbar.stream": "Stream",
  "toolbar.streamTitle": "Stream & connection",
  "toolbar.sound": "Sound",
  "toolbar.mute": "Mute remote sound",
  "toolbar.unmute": "Unmute remote sound",
  "toolbar.privacy": "Privacy",
  "toolbar.privacyOn": "Privacy screen on (physical monitor blacked out; remote can use physical & virtual screens) — click to reveal physical monitor",
  "toolbar.privacyOff": "Privacy screen off (local user can use physical monitor; remote can use physical & virtual screens) — click to black out physical monitor",
  "toolbar.windows": "Windows",
  "toolbar.windowsTitle": "Move windows between displays (Ctrl+Alt+Left/Right)",
  "win.panelTitle": "Move windows across displays",
  "win.loading": "Loading windows across displays…",
  "win.shortcutOnlyHint": "Move the focused window to an adjacent display:",
  "win.onOtherDisplays": "On other displays (click to pull here)",
  "win.onThisDisplay": "On this display (click to send)",
  "win.pullHere": "Pull here",
  "win.pullAll": "Pull all {count} windows from other displays",
  "win.returnAllPrimary": "Return all {count} windows to primary display",
  "win.sendAllTo": "Move all {count} windows to {target}",
  "win.displayShort": "Display {n}",
  "win.virtualShort": "Virtual {n}",
  "win.focused": "Focused",
  "win.focusedWindow": "Focused window",
  "win.sendToNamed": "Move to {target}",
  "win.movedOne": "Moved {app} to {target}",
  "win.pulledCount": "Pulled {count} windows to this display",
  "win.sentCount": "Moved {count} windows to {target}",
  "win.empty": "No movable application windows found.",
  "win.shortcutTip": "Shortcut: Ctrl+Alt+Left / Right to move focused window",
  "win.refresh": "Refresh",
  "win.hintVirtual": "Extended virtual display ready · Slide your physical mouse here, or click Windows to pull apps over",
  "win.hintMulti": "This host has {count} displays · Switch displays above or click Windows to pull and send apps across screens",
  "win.openScheduler": "Move windows",
  "win.gotIt": "Got it",
  "privacy.enabledToast": "Privacy screen enabled — remote physical monitor is blacked out",
  "privacy.autoEnabledToast": "Privacy screen enabled by default — physical monitor is blacked out (click Privacy to reveal)",
  "privacy.disabledToast": "Privacy screen off — physical monitor is now visible locally",
  "privacy.localExitedToast": "Local user exited privacy screen after lock-screen authentication",
  "privacy.failed": "Could not toggle privacy screen",
  "toolbar.mouse": "Mouse",
  "toolbar.mouseAria": "Toggle mouse buttons",
  "toolbar.keys": "Keys",
  "toolbar.fullscreen": "Full screen",
  "toolbar.exitFullscreen": "Exit full screen",
  "toolbar.fullscreenAria": "Toggle full screen",
  "toolbar.showControls": "Show controls",
  "toolbar.remoteInput": "Remote text input",
  "panel.displays": "Displays",
  "panel.scale": "Scale",
  "panel.fit": "Fit",
  "panel.actual": "1:1",
  "panel.openNewTab": "Open in new tab",
  "panel.openNamedNewTab": "Open {name} in new tab",
  "panel.removeVirtual": "Remove virtual display",
  "panel.moveHere": "Bring focused window here",
  "panel.movePrevious": "Move window to previous display",
  "panel.moveNext": "Move window to next display",
  "panel.moveFailed": "Could not move the window. Select a movable window and retry.",
  "panel.addVirtualRow": "+ Add virtual display",
  "panel.addVirtualTitle": "Create a virtual display matched 1:1 to this screen",
  "panel.streamMode": "Mode",
  "panel.auto": "Maxxing",
  "panel.dataSaver": "Data Saver",
  "panel.streamModeDesc": "Sharp image with best smoothness when possible. Data Saver uses less bandwidth.",
  "panel.statsHud": "Stats HUD",
  "panel.off": "Off",
  "panel.on": "On",
  "panel.sendCad": "Send Ctrl+Alt+Del",
  "sas.requiresUnlock": "CraniBox could not send Ctrl+Alt+Del to Windows.",
  "panel.advanced": "Advanced & diagnostics",
  "panel.swapCtrlCmd": "Swap Ctrl / Cmd",
  "panel.relayFixAction": "Copy AI fix prompt",
  "panel.relayFixCopied": "Copied",
  "panel.relayFixPrompt": "Read https://tailremote.com/SKILL.md and diagnose why TailRemote on {host} is relayed via {path}{detail}, then help me switch to a direct P2P connection.",
  "mode.resolution": "Resolution",
  "mode.followWindow": "Follow window",
  "mode.fixed": "Fixed",
  "mode.retina": "Retina",
  "mode.retinaAria": "Retina scaling",
  "mode.retinaNote": "macOS uses 1× or 2× scaling.",
  "mode.match": "Match my screen",
  "mode.matchSize": "Match my screen ({size})",
  "mode.matchedSize": "Matched ({size})",
  "mode.matchVirtualTitle": "Apply this resolution to the virtual display",
  "mode.matchPhysicalTitle": "Change the resolution on the host Mac’s monitor",
  "mode.restore": "Restore",
  "mode.useVirtual": "Use a virtual display",
  "mode.noPhysicalMonitor": "No physical monitor detected. Add a virtual display to match this screen.",
  "mode.hostResolution": "Host resolution",
  "transfer.uploadFailed": "Upload failed.",
  "transfer.networkError": "Network error during upload.",
  "transfer.copiedOn": "Copied on {name}",
  "transfer.copy": "Copy",
  "transfer.pasteTo": "Paste to {name}",
  "transfer.paste": "Paste",
  "transfer.downloadLabel": "Download \"{name}\" ({size})",
  "transfer.download": "Download",
  "transfer.fileCount": "{count} files",
  "transfer.queueAria": "File transfers",
  "transfer.queueTitle": "Transfers ({active} active)",
  "transfer.queueDone": "Transfers",
  "transfer.collapse": "Collapse",
  "transfer.expand": "Expand",
  "transfer.cancel": "Cancel",
  "transfer.cancelled": "Cancelled",
  "transfer.emptyFolder": "No files found in dropped folder.",
  "transfer.savedToDownloads": "Saved to Downloads",
  "transfer.savedToDesktop": "Saved to Desktop",
  "transfer.copiedToClipboard": "Copied to remote clipboard",
  "transfer.toastSavedDownloads": "Saved to Downloads · {summary}",
  "transfer.toastSavedDesktop": "Saved to Desktop · {summary}",
  "transfer.toastCopiedClipboard": "Copied to remote clipboard · {summary}",
  "transfer.savedToFolder": "Saved to {name}",
  "transfer.toastSavedFolder": "Saved to {name} · {summary}",
  "transfer.toastPastedInto": "Pasted into {name} · {summary}",
  "transfer.toastPasteManual": "Copied to remote clipboard — press {shortcut}",
  "transfer.etaSeconds": "{s}s left",
  "transfer.etaMinutes": "{m}m {s}s left",
  "transfer.folderProgress": "{name}/ ({done}/{total} files)",
  "transfer.multiProgress": "{count} items ({done}/{total} files)",
  "transfer.imageSynced": "Image synced to clipboard",
  "transfer.filesSynced": "Synced {count} file(s) to clipboard — ready to paste",
  "transfer.copyToLocalClipboard": "Copy to clipboard",
};

const packs = Object.create(null);
const inFlight = new Map();
const listeners = new Set();
let localeOverride = null;
let currentLang = 'en';
let languageListenerBound = false;

function storageKey(lang) {
  return STORAGE_PREFIX + lang + '.' + I18N_VERSION;
}

function validatePack(obj) {
  if (!obj || typeof obj !== 'object' || Array.isArray(obj)) return null;
  const proto = Object.getPrototypeOf(obj);
  if (proto !== Object.prototype && proto !== null) return null;
  const out = Object.create(null);
  let count = 0;
  for (const [k, v] of Object.entries(obj)) {
    if (typeof v !== 'string') return null;
    if (!Object.prototype.hasOwnProperty.call(EN_DICT, k)) continue;
    out[k] = v;
    count++;
  }
  return count > 0 ? out : null;
}

function readCachedPack(lang) {
  try {
    if (typeof localStorage === 'undefined') return null;
    const key = storageKey(lang);
    const raw = localStorage.getItem(key);
    if (!raw) return null;
    const valid = validatePack(JSON.parse(raw));
    if (!valid) {
      localStorage.removeItem(key);
      return null;
    }
    return valid;
  } catch {
    return null;
  }
}

function writeCachedPack(lang, pack) {
  try {
    if (typeof localStorage === 'undefined') return;
    const prefix = STORAGE_PREFIX + lang + '.';
    const key = storageKey(lang);
    const stale = [];
    for (let i = 0; i < localStorage.length; i++) {
      const k = localStorage.key(i);
      if (k && k.startsWith(prefix) && k !== key) stale.push(k);
    }
    for (const k of stale) localStorage.removeItem(k);
    localStorage.setItem(key, JSON.stringify(pack));
  } catch {}
}

function resolveBaseUrl() {
  const custom = typeof globalThis !== 'undefined' ? globalThis.__TAILREMOTE_I18N_BASE__ : null;
  if (typeof custom === 'string' && custom.trim()) {
    return custom.trim().replace(/\/+$/, '');
  }
  return DEFAULT_CDN_BASE;
}

function resolveTimeoutMs() {
  const custom = typeof globalThis !== 'undefined' ? globalThis.__TAILREMOTE_I18N_TIMEOUT_MS__ : null;
  return Number.isFinite(custom) && custom > 0 ? custom : DEFAULT_FETCH_TIMEOUT_MS;
}

function fetchPack(lang) {
  if (typeof fetch !== 'function') return Promise.resolve(null);
  const existing = inFlight.get(lang);
  if (existing) return existing;
  const url = resolveBaseUrl() + '/' + encodeURIComponent(lang) + '.json?v=' + encodeURIComponent(I18N_VERSION);
  const controller = typeof AbortController === 'function' ? new AbortController() : null;
  let timer = null;
  const promise = (async () => {
    try {
      if (controller) {
        timer = setTimeout(() => controller.abort(), resolveTimeoutMs());
      }
      const res = await fetch(url, controller ? { signal: controller.signal } : undefined);
      if (!res || !res.ok) return null;
      return validatePack(await res.json());
    } catch {
      return null;
    } finally {
      if (timer !== null) clearTimeout(timer);
      inFlight.delete(lang);
    }
  })();
  inFlight.set(lang, promise);
  return promise;
}

function matchSupportedLanguage(raw) {
  if (!raw || typeof raw !== 'string') return null;
  const s = raw.trim();
  if (!s) return null;
  if (SUPPORTED_SET.has(s)) return s;
  const lower = s.toLowerCase();
  if (lower.startsWith('zh')) {
    if (lower.includes('hant') || lower.includes('tw') || lower.includes('hk') || lower.includes('mo')) {
      return 'zh-Hant';
    }
    return 'zh-Hans';
  }
  const base = lower.split(/[-_]/)[0];
  return SUPPORTED_SET.has(base) ? base : null;
}

export function normalizeLanguage(raw) {
  return matchSupportedLanguage(raw) ?? 'en';
}

export function detectBrowserLanguage() {
  if (typeof navigator === 'undefined') return 'en';
  const list = Array.isArray(navigator.languages) && navigator.languages.length
    ? navigator.languages
    : (navigator.language ? [navigator.language] : []);
  for (const raw of list) {
    const matched = matchSupportedLanguage(raw);
    if (matched) return matched;
  }
  return 'en';
}

currentLang = detectBrowserLanguage();
if (currentLang !== 'en') {
  const cached = readCachedPack(currentLang);
  if (cached) packs[currentLang] = cached;
}

export function t(key, vars) {
  const table = packs[currentLang];
  let text = (table && table[key]) ?? (Object.prototype.hasOwnProperty.call(EN_DICT, key) ? EN_DICT[key] : key);
  if (vars) {
    for (const [k, v] of Object.entries(vars)) {
      text = text.replaceAll('{' + k + '}', String(v));
    }
  }
  return text;
}

const appliedText = new WeakMap();
const appliedTitle = new WeakMap();
const appliedPlaceholder = new WeakMap();
const appliedAria = new WeakMap();

export function applyDomI18n(root = document) {
  for (const el of root.querySelectorAll('[data-i18n]')) {
    if (appliedText.has(el) && el.textContent !== appliedText.get(el)) continue;
    const next = t(el.dataset.i18n);
    el.textContent = next;
    appliedText.set(el, next);
  }
  for (const el of root.querySelectorAll('[data-i18n-title]')) {
    if (appliedTitle.has(el) && el.title !== appliedTitle.get(el)) continue;
    const next = t(el.dataset.i18nTitle);
    el.title = next;
    appliedTitle.set(el, next);
  }
  for (const el of root.querySelectorAll('[data-i18n-placeholder]')) {
    if (appliedPlaceholder.has(el) && el.placeholder !== appliedPlaceholder.get(el)) continue;
    const next = t(el.dataset.i18nPlaceholder);
    el.placeholder = next;
    appliedPlaceholder.set(el, next);
  }
  for (const el of root.querySelectorAll('[data-i18n-aria]')) {
    const cur = typeof el.getAttribute === 'function' ? el.getAttribute('aria-label') : undefined;
    if (appliedAria.has(el) && cur !== undefined && cur !== appliedAria.get(el)) continue;
    const next = t(el.dataset.i18nAria);
    el.setAttribute('aria-label', next);
    appliedAria.set(el, next);
  }
}

export function getLanguage() {
  return currentLang;
}

export function onLanguageChange(fn) {
  listeners.add(fn);
  return () => listeners.delete(fn);
}

function notifyListeners(lang) {
  for (const fn of listeners) {
    try { fn(lang); } catch {}
  }
}

function applyDom(lang) {
  if (typeof document !== 'undefined') {
    document.documentElement.lang = lang;
    applyDomI18n(document);
  }
}

function applyTargetLanguage(next) {
  const prev = currentLang;
  currentLang = next;
  if (next === 'en') {
    applyDom('en');
    if (prev !== 'en') notifyListeners('en');
    return Promise.resolve(true);
  }
  if (!packs[next]) {
    const cached = readCachedPack(next);
    if (cached) packs[next] = cached;
  }
  if (packs[next]) {
    applyDom(next);
    if (prev !== next) notifyListeners(next);
    return Promise.resolve(true);
  }
  applyDom('en');
  if (prev !== next) notifyListeners(next);
  return fetchPack(next).then((pack) => {
    if (!pack) return false;
    packs[next] = pack;
    writeCachedPack(next, pack);
    if (currentLang !== next) return false;
    applyDom(next);
    notifyListeners(next);
    return true;
  });
}

export function setLocale(lang) {
  if (lang === null || lang === undefined || lang === '') {
    localeOverride = null;
    return applyTargetLanguage(detectBrowserLanguage());
  }
  localeOverride = normalizeLanguage(lang);
  return applyTargetLanguage(localeOverride);
}

export function initLanguage() {
  const apply = () => applyTargetLanguage(localeOverride || detectBrowserLanguage());
  const pending = apply();
  if (!languageListenerBound && typeof window !== 'undefined') {
    languageListenerBound = true;
    window.addEventListener('languagechange', () => {
      if (!localeOverride) apply();
    });
  }
  return pending;
}

export function localizeError(raw, code, status) {
  if (code?.startsWith('unlock-')) {
    const key = code.slice(7);
    return t('unlock.' + (key === 'password' ? 'password' : ['incorrect', 'limited', 'unavailable'].includes(key) ? key : 'failed'));
  }
  if (code === 'no-physical-monitor') return t('mode.noPhysicalMonitor');
  if (code === 'vdd-not-installed') return t('conn.driverMissing');
  if (code === 'vdd-disabled') return t('conn.driverDisabled');
  if (code === 'reverse-control') {
    return 'Another device is already controlling this host.';
  }
  if (code === 'session-locked') {
    return t('conn.sessionLocked');
  }
  const msg = typeof raw === 'string' ? raw.trim() : '';
  if (/^could not identify physical monitor\.?$/i.test(msg)) {
    return t('mode.noPhysicalMonitor');
  }
  if (!msg) return status ? 'Request failed. Please try again.' : 'File upload failed.';
  if (/\bsha-?256\b/i.test(msg) || /\b[0-9a-f]{64}\b/i.test(msg)) {
    return 'Could not verify the downloaded file. Please try again.';
  }
  if (
    /\bhttp(?:\s+status(?:\s+code)?)?\s+\d{3}\b/i.test(msg) ||
    /\bstatus(?:\s+code)?\s*[:=]?\s*\d{3}\b/i.test(msg)
  ) {
    return 'The host could not complete the request. Please try again.';
  }
  const cleaned = msg
    .replace(/\s*\(\s*(?:-?\d+|0x[0-9a-f]+)\s*\)/gi, '')
    .replace(/\s+\./g, '.')
    .trim();
  if (
    !cleaned ||
    /\b(?:coregraphics|cgerror|kcgerror|osstatus|hresult|nserror|nscocoaerrordomain|errno|webrtc|ice|sdp|hevc|h26[45]|decoder|decode|gpu|domexception|typeerror|invalidstateerror|operationerror|notallowederror|networkerror)\b/i.test(cleaned) ||
    /\b0x[0-9a-f]{4,}\b/i.test(cleaned)
  ) {
    return 'The host could not complete the request. Please try again.';
  }
  return cleaned;
}

export function localizeUnexpectedResponse() {
  return 'Host returned an unexpected response.';
}
