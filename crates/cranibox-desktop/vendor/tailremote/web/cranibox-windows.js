// [CraniBox] Multi-screen window scheduler, explicit toolbar entry, keyboard shortcuts,
// and first-time multi-screen / virtual-display onboarding hints.

import { api } from './api.js';
import { t } from './i18n.js';
import { el } from './panel-stream.js';

const HINT_STORAGE_KEY = 'cranibox.multiScreenHint.v1';

function displayShortLabel(display, displays) {
  const idx = displays.findIndex((d) => d.id === display.id);
  const num = idx >= 0 ? idx + 1 : 1;
  if (display.isVirtual) return t('win.virtualShort', { n: num });
  return t('win.displayShort', { n: num });
}

export function installWindowScheduler({
  toolbar,
  button,
  stage,
  openPanel,
  closePanel,
  getPanelContent,
  getHost,
  getDisplay,
  getCurrent,
  selectDisplay,
  input,
  showToast,
  restoreStageFocus,
}) {
  let hintEl = null;
  let hintTimer = null;
  let shownForVirtual = false;

  function canUseWindowManager() {
    const host = getHost();
    return Boolean(host?.windowManagerSupported) && (host?.displays?.length || 0) >= 2;
  }

  function hasMultiDisplay() {
    return (getHost()?.displays?.length || 0) >= 2;
  }

  function refresh() {
    if (!button) return;
    const show = hasMultiDisplay() && Boolean(getDisplay());
    button.hidden = !show;
    if (show) {
      const label = t('toolbar.windows');
      const labelEl = button.querySelector('.btnLabel');
      if (labelEl) labelEl.textContent = label;
      button.title = t('toolbar.windowsTitle');
      button.setAttribute('aria-label', t('toolbar.windowsTitle'));
    } else {
      dismissHint(false);
    }
  }

  function dismissHint(persist = false) {
    clearTimeout(hintTimer);
    hintTimer = null;
    if (hintEl) {
      hintEl.remove();
      hintEl = null;
    }
    if (persist) {
      try { localStorage.setItem(HINT_STORAGE_KEY, '1'); } catch {}
    }
  }

  function maybeShowOnboardingHint() {
    const host = getHost();
    const active = getDisplay();
    const displays = host?.displays || [];
    if (displays.length < 2 || !active) return;

    let dismissed = false;
    try { dismissed = localStorage.getItem(HINT_STORAGE_KEY) === '1'; } catch {}
    const isVirtualHint = Boolean(active.isVirtual) && !shownForVirtual;
    if (dismissed && !isVirtualHint) return;
    if (isVirtualHint) shownForVirtual = true;

    dismissHint(false);
    const bar = document.createElement('div');
    bar.id = 'cbMultiScreenHint';
    bar.className = 'cb-multiscreen-hint';
    bar.setAttribute('role', 'status');

    const text = document.createElement('span');
    text.className = 'cb-multiscreen-hint-text';
    text.textContent = active.isVirtual
      ? t('win.hintVirtual')
      : t('win.hintMulti', { count: displays.length });

    const actions = document.createElement('div');
    actions.className = 'cb-multiscreen-hint-actions';

    const openBtn = document.createElement('button');
    openBtn.type = 'button';
    openBtn.className = 'cb-hint-btn primary';
    openBtn.textContent = t('win.openScheduler');
    openBtn.onclick = () => {
      dismissHint(true);
      void openWindowPanel(button);
    };

    const okBtn = document.createElement('button');
    okBtn.type = 'button';
    okBtn.className = 'cb-hint-btn';
    okBtn.textContent = t('win.gotIt');
    okBtn.onclick = () => dismissHint(true);

    actions.append(openBtn, okBtn);
    bar.append(text, actions);
    stage.append(bar);
    hintEl = bar;
    hintTimer = setTimeout(() => dismissHint(false), 12000);
  }

  async function moveWindowRequest(payload) {
    const cur = getCurrent();
    if (!cur?.id) throw new Error(t('panel.moveFailed'));
    return await api('/api/windows/move', 'POST', {
      sessionID: cur.id,
      ...payload,
    });
  }

  async function openWindowPanel(trigger = button) {
    if (!hasMultiDisplay()) return;
    if (!openPanel(t('win.panelTitle'), trigger, 'windows')) return;
    const content = getPanelContent();
    const wrap = el('div', null, 'cb-win-panel');
    content.append(wrap);

    const render = async () => {
      const host = getHost();
      const active = getDisplay();
      const displays = host?.displays || [];
      if (!active || displays.length < 2) {
        closePanel();
        return;
      }

      wrap.replaceChildren();
      const statusLine = el('p', t('win.loading'), 'sub');
      wrap.append(statusLine);

      // Fallback for hosts without windowManagerSupported (e.g. Linux Wayland):
      if (!host?.windowManagerSupported) {
        wrap.replaceChildren();
        wrap.append(el('p', t('win.shortcutOnlyHint'), 'sub'));
        const row = el('div', null, 'cb-win-batch');
        const prevBtn = el('button', t('panel.movePrevious'), 'addVirtualRow');
        prevBtn.type = 'button';
        prevBtn.onclick = () => { input?.moveWindow?.('left'); closePanel(); };
        const nextBtn = el('button', t('panel.moveNext'), 'addVirtualRow');
        nextBtn.type = 'button';
        nextBtn.onclick = () => { input?.moveWindow?.('right'); closePanel(); };
        row.append(prevBtn, nextBtn);
        wrap.append(row);
        return;
      }

      let windows = [];
      let loadErr = '';
      try {
        const resp = await api('/api/windows');
        windows = Array.isArray(resp?.windows) ? resp.windows : [];
      } catch (err) {
        loadErr = err?.message || t('panel.moveFailed');
      }

      wrap.replaceChildren();
      const errBox = el('p', '', 'sub displayError');
      errBox.hidden = !loadErr;
      if (loadErr) errBox.textContent = loadErr;
      wrap.append(errBox);

      const otherWindows = windows.filter((w) => w.displayId !== active.id);
      const hereWindows = windows.filter((w) => w.displayId === active.id);
      const primaryDisplay = displays.find((d) => d.primary && d.id !== active.id)
        || displays.find((d) => !d.isVirtual && d.id !== active.id)
        || displays.find((d) => d.id !== active.id);

      // Batch quick actions
      const batch = el('div', null, 'cb-win-batch');
      if (otherWindows.length > 0) {
        const pullAll = el('button', t('win.pullAll', { count: otherWindows.length }), 'addVirtualRow cb-win-primary');
        pullAll.type = 'button';
        pullAll.onclick = async () => {
          pullAll.disabled = true;
          try {
            const res = await moveWindowRequest({ targetDisplayId: active.id, allOther: true });
            showToast?.(t('win.pulledCount', { count: res?.moved ?? otherWindows.length }), 2800);
            await render();
          } catch (e) {
            errBox.textContent = e?.message || t('panel.moveFailed');
            errBox.hidden = false;
            pullAll.disabled = false;
          }
        };
        batch.append(pullAll);
      }

      if (hereWindows.length > 0 && primaryDisplay) {
        const sendLabel = active.isVirtual
          ? t('win.returnAllPrimary', { count: hereWindows.length })
          : t('win.sendAllTo', { count: hereWindows.length, target: displayShortLabel(primaryDisplay, displays) });
        const sendAll = el('button', sendLabel, 'addVirtualRow');
        sendAll.type = 'button';
        sendAll.onclick = async () => {
          sendAll.disabled = true;
          try {
            const res = await moveWindowRequest({
              sourceDisplayId: active.id,
              targetDisplayId: primaryDisplay.id,
            });
            showToast?.(t('win.sentCount', { count: res?.moved ?? hereWindows.length, target: primaryDisplay.name }), 3000);
            await render();
          } catch (e) {
            errBox.textContent = e?.message || t('panel.moveFailed');
            errBox.hidden = false;
            sendAll.disabled = false;
          }
        };
        batch.append(sendAll);
      }
      if (batch.children.length > 0) wrap.append(batch);

      // Other displays' windows (1-click Pull Here!)
      if (otherWindows.length > 0) {
        wrap.append(el('div', t('win.onOtherDisplays'), 'cb-win-group-title'));
        const list = el('div', null, 'cb-win-list');
        for (const win of otherWindows) {
          const row = el('div', null, 'cb-win-row');
          const info = el('div', null, 'cb-win-info');
          info.append(
            el('span', win.title || win.app, 'cb-win-title'),
            el('span', `${win.app} · ${win.displayName}`, 'cb-win-meta'),
          );
          const pullBtn = el('button', t('win.pullHere'), 'cb-win-action primary');
          pullBtn.type = 'button';
          pullBtn.onclick = async () => {
            pullBtn.disabled = true;
            try {
              await moveWindowRequest({ windowId: win.id, targetDisplayId: active.id, focus: true });
              showToast?.(t('win.movedOne', { app: win.app, target: active.name }), 2600);
              await render();
            } catch (e) {
              errBox.textContent = e?.message || t('panel.moveFailed');
              errBox.hidden = false;
              pullBtn.disabled = false;
            }
          };
          row.append(info, pullBtn);
          list.append(row);
        }
        wrap.append(list);
      }

      // Current display's windows (1-click Send to target display!)
      if (hereWindows.length > 0) {
        wrap.append(el('div', t('win.onThisDisplay'), 'cb-win-group-title'));
        const list = el('div', null, 'cb-win-list');
        const otherDisplays = displays.filter((d) => d.id !== active.id);
        for (const win of hereWindows) {
          const row = el('div', null, 'cb-win-row');
          const info = el('div', null, 'cb-win-info');
          info.append(
            el('span', win.title || win.app, 'cb-win-title'),
            el('span', win.focused ? `${win.app} · ${t('win.focused')}` : win.app, 'cb-win-meta'),
          );
          const targets = el('div', null, 'cb-win-targets');
          for (const target of otherDisplays) {
            const sendBtn = el('button', '→ ' + displayShortLabel(target, displays), 'cb-win-action');
            sendBtn.type = 'button';
            sendBtn.title = t('win.sendToNamed', { target: target.name });
            sendBtn.onclick = async () => {
              sendBtn.disabled = true;
              try {
                await moveWindowRequest({ windowId: win.id, targetDisplayId: target.id, focus: true });
                showToast?.(t('win.movedOne', { app: win.app, target: target.name }), 3000);
                await render();
              } catch (e) {
                errBox.textContent = e?.message || t('panel.moveFailed');
                errBox.hidden = false;
                sendBtn.disabled = false;
              }
            };
            targets.append(sendBtn);
          }
          row.append(info, targets);
          list.append(row);
        }
        wrap.append(list);
      }

      if (windows.length === 0 && !loadErr) {
        wrap.append(el('p', t('win.empty'), 'sub'));
      }

      const foot = el('div', null, 'cb-win-foot');
      foot.append(el('span', t('win.shortcutTip'), 'sub'));
      const refreshBtn = el('button', t('win.refresh'), 'cb-win-action');
      refreshBtn.type = 'button';
      refreshBtn.onclick = () => void render();
      foot.append(refreshBtn);
      wrap.append(foot);
    };

    await render();
  }

  // Keyboard shortcut: Ctrl+Alt+ArrowLeft / ArrowRight moves focused window to prev/next display.
  async function moveFocusedByStep(delta) {
    const host = getHost();
    const active = getDisplay();
    const displays = host?.displays || [];
    if (displays.length < 2 || !active) return;
    if (!host?.windowManagerSupported) {
      input?.moveWindow?.(delta < 0 ? 'left' : 'right');
      return;
    }
    const curIdx = Math.max(0, displays.findIndex((d) => d.id === active.id));
    const nextIdx = (curIdx + delta + displays.length) % displays.length;
    const target = displays[nextIdx];
    try {
      const res = await moveWindowRequest({ focusedOnly: true, targetDisplayId: target.id });
      const app = res?.app || t('win.focusedWindow');
      showToast?.(t('win.movedOne', { app, target: target.name }), 3000);
    } catch {
      showToast?.(t('panel.moveFailed'), 2800);
    }
  }

  window.addEventListener('keydown', (e) => {
    if (!e.ctrlKey || !e.altKey || e.metaKey || e.shiftKey) return;
    if (e.code !== 'ArrowLeft' && e.code !== 'ArrowRight') return;
    if (!hasMultiDisplay()) return;
    e.preventDefault();
    e.stopPropagation();
    void moveFocusedByStep(e.code === 'ArrowLeft' ? -1 : 1);
  }, true);

  if (button) {
    button.onclick = () => {
      dismissHint(true);
      void openWindowPanel(button);
    };
  }

  return {
    refresh,
    open: openWindowPanel,
    maybeShowOnboardingHint,
    dismissHint,
  };
}
