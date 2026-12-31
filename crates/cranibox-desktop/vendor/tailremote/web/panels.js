import { installBarDrag } from './mobile-ui.js';
import { api, resolveUrl } from './api.js';
import { createVirtualDisplay, virtualDisplayBlocker, displayModeControls, getDisplayModeVersion, resolveOfferMaxSize, viewerMatchTarget, windowsDisplayModes } from './display-mode.js';
import { localizeError, onLanguageChange, t } from './i18n.js';
import { el, formatNetworkPath, renderStreamPanel, segmentedField } from './panel-stream.js';

export { formatNetworkPath };

const $ = (id) => document.getElementById(id);

function formatDisplayMeta(d) {
  const scaleText = Number((d.pixelWidth / d.width).toFixed(2)) + '×';
  return `${d.width} × ${d.height} · ${scaleText}`;
}

function rowIconSvg(d) {
  const ns = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(ns, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('width', '14');
  svg.setAttribute('height', '14');
  svg.setAttribute('fill', 'none');
  svg.setAttribute('stroke', 'currentColor');
  svg.setAttribute('stroke-width', '1.75');
  svg.setAttribute('stroke-linecap', 'round');
  svg.setAttribute('stroke-linejoin', 'round');
  svg.setAttribute('aria-hidden', 'true');
  const path = document.createElementNS(ns, 'path');
  path.setAttribute('d', d);
  svg.append(path);
  return svg;
}

export function installPanels({
  panel,
  toolbar,
  zoom,
  touchViewer,
  input,
  getHost,
  setHost,
  getDisplay,
  setDisplay,
  getPrefs,
  getSwapCtrlCmd,
  setSwapCtrlCmd,
  getCurrent,
  save,
  streamMode,
  enqueueStreamUpdate,
  selectDisplay,
  beginSelection,
  getSelectionGeneration,
  isSelectionCurrent,
  connect,
  scheduleVirtualResize,
  hdrChanged,
  onHdrChange,
  load,
  refreshBadges,
  refreshHud,
  onDataSaverDisabled,
  subscribeRtcStats,
  getLatestRtcStats,
  scheduleHide,
  clearHideTimer,
  showToast,
  restoreStageFocus,
}) {
  installBarDrag(toolbar, clearHideTimer, scheduleHide, restoreStageFocus);
  const content = $('panelContent');
  let activeTrigger = null;
  let disposeStream = null;
  let disposeModes = () => {};
  let syncDataSaverUi = null;
  let syncOpenDisplayPanel = null;
  let creatingVirtualDisplay = false;

  function closePanel() {
    if (!panel.open) return;
    disposeModes();
    panel.close();
  }

  function openPanel(title, trigger, kind = '') {
    if (!getPrefs() || !getDisplay()) return false;
    if (panel.open && activeTrigger === trigger) {
      closePanel();
      return false;
    }
    if (activeTrigger) activeTrigger.setAttribute('aria-expanded', 'false');
    disposeStream?.();
    disposeStream = null;
    input.releaseAll();
    disposeModes();
    syncDataSaverUi = null;
    syncOpenDisplayPanel = null;
    content.replaceChildren();
    if (kind) panel.dataset.kind = kind;
    else delete panel.dataset.kind;
    panel.setAttribute('aria-label', title);
    activeTrigger = trigger || null;
    if (activeTrigger) activeTrigger.setAttribute('aria-expanded', 'true');
    if (!panel.open) panel.show();
    clearHideTimer();
    return true;
  }

  panel.addEventListener('close', () => {
    if (panel.open) return;
    delete panel.dataset.kind;
    disposeModes();
    syncDataSaverUi = null;
    syncOpenDisplayPanel = null;
    disposeStream?.();
    disposeStream = null;
    const trigger = activeTrigger;
    if (activeTrigger) {
      activeTrigger.setAttribute('aria-expanded', 'false');
      activeTrigger = null;
    }
    restoreStageFocus?.(panel);
    if (trigger) restoreStageFocus?.(trigger);
    scheduleHide();
  });
  document.addEventListener('pointerdown', (e) => {
    if (!panel.open) return;
    if (panel.contains(e.target) || toolbar.contains(e.target)) return;
    if (panel.querySelector('details[open]')) return;
    closePanel();
  });
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && panel.open) {
      e.preventDefault();
      closePanel();
    }
  });

  async function openDisplayPanel(trigger = $('displayButton')) {
    if (!openPanel(t('toolbar.display'), trigger, 'display')) return;
    const listBox = el('div', null, 'displaySection');
    content.append(listBox);

    const hostSnapshot = getHost();
    const clearDisplayError = () => listBox.querySelectorAll('.displayError').forEach((n) => n.remove());
    const showDisplayError = (msg) => {
      clearDisplayError();
      listBox.append(el('p', msg, 'sub displayError'));
    };

    const renderDisplayList = (hostData) => {
      const nodes = [];
      const activeDisplay = getDisplay();
      for (const d of hostData.displays || []) {
        const isCurrent = d.id === activeDisplay?.id;
        const row = el('div', null, 'displayRow' + (isCurrent ? ' active' : ''));
        const main = el('button', null, 'displayRowMain');
        main.type = 'button';
        main.disabled = isCurrent;
        if (isCurrent) main.setAttribute('aria-current', 'true');
        const info = el('span', null, 'rowInfo');
        info.append(
          el('span', d.name, 'rowTitle'),
          el('span', formatDisplayMeta(d), 'rowMeta'),
        );
        main.append(info);
        main.onclick = () => {
          if (d.id === getDisplay()?.id) return;
          closePanel();
          selectDisplay(d, true);
        };

        const actions = el('div', null, 'displayRowActions');
        if (d.isVirtual) {
          const remove = el('button', null, 'rowIconBtn danger');
          remove.type = 'button';
          remove.title = t('panel.removeVirtual');
          remove.setAttribute('aria-label', t('panel.removeVirtual'));
          remove.append(rowIconSvg('M4.5 4.5l7 7M11.5 4.5l-7 7'));
          remove.onclick = async () => {
            clearDisplayError();
            remove.disabled = true;
            const removalGeneration = getSelectionGeneration();
            try {
              await api('/api/displays/' + encodeURIComponent(d.id), 'DELETE');
              if (!isSelectionCurrent(removalGeneration)) return;
              closePanel();
              if (getDisplay()?.id === d.id) {
                const refreshed = await api('/api/status');
                if (!isSelectionCurrent(removalGeneration)) return;
                setHost(refreshed);
                const fallback = refreshed.displays.find((item) => item.primary) || refreshed.displays[0];
                if (fallback) await selectDisplay(fallback, true);
                else {
                  history.replaceState(null, '', resolveUrl('/'));
                  await load({ autoCreate: false });
                }
              }
            } catch (error) {
              remove.disabled = false;
              showDisplayError(error.message);
            }
          };
          actions.append(remove);
        }

        const link = el('a', null, 'rowIconBtn');
        link.href = resolveUrl('/display/' + encodeURIComponent(d.id));
        link.target = '_blank';
        link.rel = 'noopener';
        link.title = t('panel.openNewTab');
        link.setAttribute('aria-label', t('panel.openNamedNewTab', { name: d.name }));
        link.append(rowIconSvg('M5.5 4.5h6v6M11.5 4.5l-7 7'));
        actions.append(link);
        row.append(main, actions);
        nodes.push(row);
      }

      if (hostData.displays?.length > 1) {
        const move = (title, callback) => {
          const button = el('button', title, 'addVirtualRow');
          button.type = 'button';
          button.onclick = async () => {
            button.disabled = true;
            clearDisplayError();
            try {
              if (!getCurrent()?.id || !(await callback())) throw new Error();
              closePanel();
            } catch {
              showDisplayError(t('panel.moveFailed'));
            } finally {
              button.disabled = false;
            }
          };
          nodes.push(button);
        };
        if (hostData.platform === 'macos') {
          move(t('panel.moveHere'), async () => {
            await api('/api/displays/' + encodeURIComponent(getDisplay().id) + '/move-window', 'POST', {
              sessionID: getCurrent().id,
            });
            return true;
          });
        } else if (hostData.platform === 'windows' || hostData.platform === 'linux') {
          move(t('panel.movePrevious'), () => input.moveWindow('left'));
          move(t('panel.moveNext'), () => input.moveWindow('right'));
        }
      }

      if (hostData.virtualDisplays !== false && !(hostData.displays || []).some((d) => d.isVirtual)) {
        const add = el('button', t('panel.addVirtualRow'), 'addVirtualRow');
        add.type = 'button';
        add.title = t('panel.addVirtualTitle');
        add.disabled = creatingVirtualDisplay;
        add.onclick = async () => {
          if (creatingVirtualDisplay) return;
          const blocker = virtualDisplayBlocker(hostData);
          if (blocker) { showDisplayError(t(blocker)); return; }
          clearDisplayError();
          creatingVirtualDisplay = true;
          add.disabled = true;
          const creationGeneration = beginSelection();
          closePanel();
          try {
            const created = await createVirtualDisplay(hostData);
            if (!isSelectionCurrent(creationGeneration)) return;
            setHost({ ...hostData, displays: [...hostData.displays, created] });
            await selectDisplay(created, true, creationGeneration, false);
          } catch (error) {
            if (!isSelectionCurrent(creationGeneration)) return;
            if (showToast) showToast(error.message, 5000);
            else showDisplayError(error.message);
          } finally {
            creatingVirtualDisplay = false;
            const activeAdd = content.querySelector('.addVirtualRow');
            if (activeAdd) activeAdd.disabled = false;
          }
        };
        nodes.push(add);
      }
      listBox.replaceChildren(...nodes);
    };

    // Render cached displays immediately on open.
    renderDisplayList(hostSnapshot);

    const showModes =
      (getDisplay()?.isVirtual ? hostSnapshot.virtualDisplayModes ?? hostSnapshot.displayModes : hostSnapshot.displayModes) !== false &&
      (hostSnapshot.platform !== 'linux' || Boolean(getDisplay()?.isVirtual));
    let modeHost = null;
    const geometryChanged = (a, b) =>
      !a || !b || a.width !== b.width || a.height !== b.height || a.pixelWidth !== b.pixelWidth || a.pixelHeight !== b.pixelHeight;
    const renderModeControls = (hostData) => {
      if (!modeHost || !showModes) return;
      if (modeHost.hidden) { disposeModes(); modeHost.replaceChildren(); return; }
      disposeModes();
      modeHost.replaceChildren();
      const generation = getSelectionGeneration();
      const modeChanged = (updated, applied) => {
        const prevDisplay = getDisplay();
        if (!isSelectionCurrent(generation) || !prevDisplay) return;
        if (prevDisplay.id !== updated.id && !(applied && prevDisplay.isVirtual && updated.isVirtual)) return;
        const resized = geometryChanged(prevDisplay, updated);
        const currentHost = getHost();
        if (currentHost?.displays) {
          setHost({
            ...currentHost,
            displays: currentHost.displays.map((d) => (d.id === prevDisplay.id ? updated : d)),
          });
        }
        setDisplay(updated);
        refreshBadges();
        if (!touchViewer && getPrefs() && (applied || resized)) zoom.setViewMode(getPrefs().view);
        if (listBox.isConnected) {
          const activeMeta = listBox.querySelector('.displayRow.active .rowMeta');
          if (activeMeta) activeMeta.textContent = formatDisplayMeta(updated);
        } else if (applied) {
          syncOpenDisplayPanel?.(updated);
        }
        if (!applied) return onHdrChange();
        const connState = getCurrent()?.pc?.connectionState;
        if (hdrChanged() || updated.reconnectRequired || !getCurrent()?.id || connState === 'failed' || connState === 'disconnected' || connState === 'closed') return connect();
      };
      if (hostData.platform === 'windows') {
        disposeModes = windowsDisplayModes(modeHost, getDisplay(), modeChanged, () => getCurrent()?.id);
      } else {
        disposeModes = displayModeControls(modeHost, getDisplay().id, modeChanged, hostData);
      }
    };
    syncOpenDisplayPanel = (updated) => {
      if (!listBox.isConnected || getDisplay()?.id !== updated.id) return;
      const activeMeta = listBox.querySelector('.displayRow.active .rowMeta');
      if (activeMeta) activeMeta.textContent = formatDisplayMeta(updated);
      if (!modeHost?.querySelector('fieldset:disabled')) renderModeControls(getHost());
    };
    if (!touchViewer || showModes) {
      content.append(el('div', null, 'panelDivider'));

      const controlsBox = el('div', null, 'controlsSection');
      content.append(controlsBox);
      let selectScale, selectResolution;
      const syncResolution = (follow) => {
        selectResolution(follow ? 'follow' : 'fixed');
        modeHost.hidden = follow;
        renderModeControls(getHost());
      };
      if (!touchViewer) {
        selectScale = segmentedField(
          controlsBox,
          t('panel.scale'),
          [
            ['fit', t('panel.fit')],
            ['actual', t('panel.actual')],
          ],
          zoom.viewMode,
          (mode) => {
            const prefs = getPrefs();
            if (!prefs || (prefs.view === mode && zoom.viewMode === mode)) return;
            prefs.view = mode;
            if (selectResolution && mode === 'actual') {
              prefs.followWindow = false;
              syncResolution(false);
            }
            save();
            zoom.setViewMode(mode);
            if (mode === 'fit') scheduleVirtualResize();
          },
        );
      }
      if (showModes) {
        modeHost = el('div', null, 'modeHost');
        if (!touchViewer && getDisplay().isVirtual && ['macos', 'windows'].includes(hostSnapshot.platform)) {
          const follow = getPrefs().followWindow && getPrefs().view !== 'actual';
          modeHost.hidden = follow;
          selectResolution = segmentedField(controlsBox, t('mode.resolution'),
            [['follow', t('mode.followWindow')], ['fixed', t('mode.fixed')]],
            follow ? 'follow' : 'fixed', mode => {
              const prefs = getPrefs();
              if (!prefs) return;
              prefs.followWindow = mode === 'follow';
              if (prefs.followWindow && prefs.view === 'actual') {
                prefs.view = 'fit';
                selectScale('fit');
                zoom.setViewMode('fit');
              }
              save();
              syncResolution(prefs.followWindow);
              scheduleVirtualResize();
            });
        }
        controlsBox.append(modeHost);
        renderModeControls(hostSnapshot);
      }
    }
    const generation = getSelectionGeneration();
    const listSignature = (h) =>
      JSON.stringify([
        h.virtualDisplays !== false,
        (h.displays || []).map((d) => [d.id, d.name, d.width, d.height, d.pixelWidth, d.pixelHeight, Boolean(d.isVirtual), Boolean(d.canRestore)]),
      ]);
    const initialSignature = listSignature(hostSnapshot);

    const statusVersion = getDisplayModeVersion();
    let latestHost;
    try {
      latestHost = await api('/api/status');
      if (!isSelectionCurrent(generation) || !listBox.isConnected) return;
      if (statusVersion !== getDisplayModeVersion() || modeHost?.querySelector('fieldset:disabled')) return;
      setHost(latestHost);
    } catch (error) {
      if (listBox.isConnected) listBox.append(el('p', error.message, 'sub'));
      return;
    }
    const prevDisplay = getDisplay();
    if (!prevDisplay) return;
    const latestDisplay = (latestHost.displays || []).find((d) => d.id === prevDisplay.id);
    const resized = Boolean(latestDisplay && geometryChanged(prevDisplay, latestDisplay));
    const displayChanged =
      resized ||
      (latestDisplay &&
        (Boolean(latestDisplay.hdr) !== Boolean(prevDisplay.hdr) ||
          Boolean(latestDisplay.canRestore) !== Boolean(prevDisplay.canRestore) ||
          Boolean(latestDisplay.isVirtual) !== Boolean(prevDisplay.isVirtual)));
    if (displayChanged) {
      setDisplay(latestDisplay);
      onHdrChange();
      refreshBadges();
      if (!touchViewer && resized && getPrefs()) zoom.setViewMode(getPrefs().view);
    }
    if (listSignature(latestHost) !== initialSignature) {
      renderDisplayList(latestHost);
    }
    if (displayChanged) {
      renderModeControls(latestHost);
    }
  }
  $('displayButton').onclick = () => openDisplayPanel($('displayButton'));

  function updateLiveStream(payload, onSuccess) {
    const session = getCurrent();
    if (session) session.pendingFps = payload.fps;
    enqueueStreamUpdate(session, async () => {
      try {
        while (session?.switching) {
          await session.switching;
          if (getCurrent() !== session) return;
        }
        await applyLiveStream(payload, (cur) => {
          if (cur.pendingFps === payload.fps) cur.pendingFps = null;
          onSuccess?.(cur);
        });
      } finally {
        if (session && session.pendingFps === payload.fps) session.pendingFps = null;
      }
    });
  }

  async function applyLiveStream(payload, onSuccess) {
    const current = getCurrent();
    if (current?.id) {
      try {
        const sizeChanged = payload.updateMaxSize &&
          ((current.offerMaxSize?.maxWidth ?? 0) !== payload.maxWidth ||
           (current.offerMaxSize?.maxHeight ?? 0) !== payload.maxHeight);
        const res = await api('/api/sessions/' + encodeURIComponent(current.id) + '/stream', 'POST', payload);
        if (!sizeChanged || res?.maxSizeApplied === true) {
          if (getCurrent() === current) onSuccess?.(current);
          return;
        }
      } catch {
      }
    }
    if (current !== getCurrent()) return;
    connect();
  }

  function setDataSaver(enabled) {
    const currentPrefs = getPrefs();
    if (!currentPrefs) return;
    currentPrefs.dataSaver = Boolean(enabled);
    const mode = streamMode(currentPrefs);
    currentPrefs.fps = mode.fps;
    save();
    refreshBadges();
    syncDataSaverUi?.(currentPrefs.dataSaver);
    if (hdrChanged()) return connect();
    const nextMaxSize = resolveOfferMaxSize(touchViewer, getDisplay(), currentPrefs.dataSaver);
    updateLiveStream({
      ...mode,
      updateMaxSize: true,
      maxWidth: nextMaxSize?.maxWidth ?? 0,
      maxHeight: nextMaxSize?.maxHeight ?? 0,
    }, (session) => {
      session.offerMaxSize = nextMaxSize;
      session.fps = mode.fps;
      if (!enabled && !getPrefs()?.dataSaver) onDataSaverDisabled?.();
    });
  }

  $('qualityButton').onclick = () => {
    if (!openPanel(t('toolbar.stream'), $('qualityButton'))) return;
    const streamPanel = renderStreamPanel({
      panel,
      content,
      touchViewer,
      input,
      getHost,
      getPrefs,
      getSwapCtrlCmd,
      setSwapCtrlCmd,
      getCurrent,
      save,
      setDataSaver,
      refreshHud,
      subscribeRtcStats,
      getLatestRtcStats,
      closePanel,
    });
    syncDataSaverUi = streamPanel.syncDataSaverUi;
    disposeStream = streamPanel.dispose;
  };

  return {
    openPanel,
    closePanel,
    getPanelContent: () => content,
    openDisplayPanel,
    setDataSaver,
    syncDisplay: d => syncOpenDisplayPanel?.(d),
  };
}

function viewerName() {
  const ua = navigator.userAgent;
  const browser = /Edg/.test(ua) ? 'Edge' : /Firefox|FxiOS/.test(ua) ? 'Firefox' :
    /Chrome|CriOS/.test(ua) ? 'Chrome' : /Safari/.test(ua) ? 'Safari' : 'Web Viewer';
  const os = /Android/.test(ua) ? 'Android' : /iPhone|iPad/.test(ua) ? 'iOS' :
    /Macintosh/.test(ua) ? 'macOS' : /Windows/.test(ua) ? 'Windows' :
    /CrOS/.test(ua) ? 'ChromeOS' : /Linux/.test(ua) ? 'Linux' : '';
  return os ? browser + ' on ' + os : browser;
}

export function initConnectionAuth({ showConnection, getHost, load }) {
  const authForm = $('authForm');
  const connection = $('connection');
  const syncAuthViewport = () => {
    const vv = window.visualViewport;
    if (!vv || connection.hidden || (authForm.hidden && $('unlockForm').hidden)) {
      connection.style.removeProperty('--auth-lift');
      return;
    }
    const card = connection.querySelector('.connectionCard').getBoundingClientRect();
    const currentLift = parseFloat(connection.style.getPropertyValue('--auth-lift')) || 0;
    const top = vv.offsetTop + Math.max(8, (vv.height - card.height) / 2);
    const lift = top - card.top + currentLift;
    connection.style.setProperty('--auth-lift', lift + 'px');
  };
  window.addEventListener('resize', syncAuthViewport);
  window.visualViewport?.addEventListener('resize', syncAuthViewport);
  window.visualViewport?.addEventListener('scroll', syncAuthViewport);
  new MutationObserver(syncAuthViewport).observe(connection, {
    attributes: true, attributeFilter: ['hidden'], subtree: true,
  });
  const authCells = [...authForm.querySelectorAll('.authCode input')];
  let authPending = false;
  let authComposing = false;
  let gate;
  const authReady = () => authForm.classList.toggle('pending', authPending);
  const canSubmitAuth = () => !authPending && authCells.every(cell => cell.value);
  const editAuth = () => {
    authForm.classList.remove('invalid');
    $('authError').hidden = true;
    for (const cell of authCells) cell.removeAttribute('aria-invalid');
  };
  const fillAuth = (text, index) => {
    editAuth();
    const code = text.trim().toUpperCase().replace(/[^A-Z0-9]/g, '');
    if (code.length > 6) {
      resetCode(true);
      return;
    }
    if (code.length >= 6) index = 0;
    const chars = code.slice(0, 6 - index);
    for (let i = 0; i < chars.length; i++) authCells[index + i].value = chars[i];
    if (!chars.length) authCells[index].value = '';
    authCells[Math.min(index + chars.length, 5)].focus();
    authReady();
    if (canSubmitAuth()) authForm.requestSubmit();
  };
  authCells.forEach((cell, index) => {
    cell.onfocus = () => cell.select();
    cell.addEventListener('compositionstart', () => { authComposing = true; });
    cell.addEventListener('compositionend', () => { authComposing = false; fillAuth(cell.value, index); });
    cell.oninput = event => {
      if (!authComposing && !event.isComposing) fillAuth(event.data || cell.value, index);
    };
    cell.onpaste = event => {
      event.preventDefault();
      fillAuth(event.clipboardData.getData('text'), index);
    };
    cell.onkeydown = event => {
      if (authComposing || event.isComposing || event.keyCode === 229) return;
      if (event.key === 'Backspace') {
        event.preventDefault();
        editAuth();
        const target = cell.value ? index : Math.max(index - 1, 0);
        authCells[target].value = '';
        authCells[target].focus();
        authReady();
      } else if (event.key === 'ArrowLeft' || event.key === 'ArrowRight') {
        event.preventDefault();
        authCells[Math.max(0, Math.min(5, index + (event.key === 'ArrowLeft' ? -1 : 1)))].focus();
      }
    };
  });
  const resetCode = invalid => {
    authForm.reset();
    authForm.classList.remove('invalid');
    if (invalid) {
      void authForm.offsetWidth;
      authForm.classList.add('invalid');
    }
    for (const cell of authCells) cell.setAttribute('aria-invalid', String(invalid));
    authCells[0].focus();
  };
  const showDenied = () => {
    $('authError').textContent = t('conn.denied');
    $('authError').hidden = false;
  };
  onLanguageChange(() => {
    if (!$('authError').hidden) showDenied();
    if (!authForm.hidden) $('connectionTitle').textContent = t('conn.authPlaceholder');
    if (!$('unlockForm').hidden) $('connectionTitle').textContent = t('unlock.title');
  });
  const hideAuth = () => {
    gate?.abort();
    authForm.hidden = true;
    $('authError').hidden = true;
  };
  const connect = signal => {
    if (signal.aborted) return;
    authForm.reset();
    showConnection(t('conn.connecting'));
    load();
  };
  const startApproval = async signal => {
    const controller = new AbortController();
    let timer, expiry;
    const stop = () => {
      clearTimeout(timer);
      clearTimeout(expiry);
      controller.abort();
    };
    signal.onabort = stop;
    const post = (path, body) => fetch(path, {
      method: 'POST', signal: controller.signal, headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    });
    const finish = status => {
      stop();
      if (status === 403) showDenied();
    };
    try {
      const info = await api('/api/auth-info', 'GET', undefined, { signal });
      if (signal.aborted || !info.methods.includes('approval')) return;
      const response = await post('/api/pair-request', { name: viewerName(), platform: 'web' });
      if (signal.aborted) return;
      if (response.status !== 202) return finish(response.status);
      const { request, expiresIn } = await response.json();
      if (signal.aborted) return;
      expiry = setTimeout(stop, expiresIn * 1000);
      const poll = async () => {
        try {
          const result = await post('/api/pair-result', { request });
          if (controller.signal.aborted) return;
          if (result.status === 200) return connect(signal);
          if (result.status === 202) timer = setTimeout(poll, 1200);
          else if (result.status === 429) {
            const delay = Number(result.headers.get('Retry-After')) * 1000;
            timer = setTimeout(poll, Math.max(2400, delay || 0));
          } else finish(result.status);
        } catch {
          if (!signal.aborted) stop();
        }
      };
      timer = setTimeout(poll, 1200);
    } catch {
      if (!signal.aborted) stop();
    }
  };
  const showAuth = (visit = false) => {
    if (!authForm.hidden && !gate?.signal.aborted) return;
    showConnection(t('conn.authPlaceholder'));
    gate = new AbortController();
    authForm.hidden = false;
    resetCode(false);
    if (visit) startApproval(gate.signal);
  };
  window.addEventListener('pagehide', () => gate?.abort());
  authForm.onsubmit = async event => {
    event.preventDefault();
    if (!canSubmitAuth()) return;
    const { signal } = gate;
    const code = authCells.map(cell => cell.value).join('');
    authPending = true;
    authReady();
    try {
      await api('/api/auth', 'POST', { method: 'code', code }, { signal });
      connect(signal);
    } catch (error) {
      if (signal.aborted) return;
      resetCode(true);
      if (error.status === 403) showDenied();
    } finally {
      authPending = false;
      authReady();
    }
  };

  const unlockForm = $('unlockForm');
  const unlockInput = $('unlockInput');
  const showLocked = (canUnlock = getHost()?.canUnlock) => {
    if (!canUnlock) { showConnection(t('conn.sessionLocked'), true); return; }
    showConnection(t('unlock.title'));
    unlockForm.classList.remove('invalid');
    unlockInput.removeAttribute('aria-invalid');
    $('unlockError').hidden = true;
    $('unlockSubmit').disabled = false;
    unlockForm.hidden = false;
    setTimeout(() => unlockInput.focus(), 0);
  };
  unlockInput.oninput = () => {
    unlockForm.classList.remove('invalid');
    unlockInput.removeAttribute('aria-invalid');
    $('unlockError').hidden = true;
  };
  unlockForm.onsubmit = async event => {
    event.preventDefault();
    if ($('unlockSubmit').disabled) return;
    const password = unlockInput.value;
    unlockInput.value = '';
    if (!password) return;
    $('unlockSubmit').disabled = true;
    $('unlockError').hidden = true;
    try {
      await api('/api/unlock', 'POST', { password });
      showConnection(t('conn.connecting'));
      await load();
    } catch (error) {
      if (error.authRequired || error.status === 401 && !error.code) showAuth(true);
      else {
        unlockForm.classList.remove('invalid');
        void unlockForm.offsetWidth;
        unlockForm.classList.add('invalid');
        unlockInput.setAttribute('aria-invalid', 'true');
        const showMsg = error.status === 429 || error.code === 'unlock-rate-limited';
        $('unlockError').textContent = showMsg ? error.message : '';
        $('unlockError').hidden = !showMsg;
        unlockInput.focus();
      }
    } finally {
      $('unlockSubmit').disabled = false;
    }
  };
  return { showAuth, hideAuth, showLocked };
}
