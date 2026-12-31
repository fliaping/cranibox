import { api, BASE_PATH, readStorage, resolveUrl, writeStorage } from './api.js';
import { setAudioOffer } from './codec.js';
import { virtualResizeController, createVirtualDisplay, virtualDisplayBlocker, resolveOfferMaxSize, sameOfferMaxSize, viewerMatchTarget, virtualTarget } from './display-mode.js';
import { installDisplaySwitcher } from './display-switcher.js';
import { initLanguage, onLanguageChange, t } from './i18n.js';
import { createZoom, createDesktopView } from './zoom.js';
import { installInput } from './input.js';
import { installTransfer } from './transfer.js';
import { installMobileUI } from './mobile-ui.js';
import { installPanels } from './panels.js';
import { $, initOverlay } from './overlay.js';
import { initSession } from './session.js';
import { createHostCursorOverlay } from './cranibox-host-cursor.js';
import { installWindowScheduler } from './cranibox-windows.js';

function measureViewerHz() {
  return new Promise((resolve) => {
    let done = false;
    let rafId = 0;
    const finish = (hz) => {
      if (done) return;
      done = true;
      clearTimeout(fallback);
      if (rafId) cancelAnimationFrame(rafId);
      resolve(hz);
    };
    const fallback = setTimeout(() => finish(60), 400);
    const deltas = [];
    let last = null;
    let skipped = 0;
    const step = (now) => {
      rafId = 0;
      if (done) return;
      if (last !== null) {
        const dt = now - last;
        if (dt > 0) {
          if (skipped < 2) skipped++;
          else deltas.push(dt);
        }
      }
      last = now;
      if (deltas.length < 14) {
        rafId = requestAnimationFrame(step);
        return;
      }
      deltas.sort((a, b) => a - b);
      const median = deltas[Math.floor(deltas.length / 2)];
      const hz = median > 0 ? 1000 / median : 60;
      finish(hz >= 110 ? 120 : hz >= 82 ? 90 : 60);
    };
    rafId = requestAnimationFrame(step);
  });
}

const DEFAULTS = {
  dataSaver: false,
  // Remote desktop sound starts muted so connecting never unexpectedly plays
  // the remote computer through the controller's physical speakers.
  audio: false,
  // This marker distinguishes an explicit user choice from the old audio=true default.
  audioOptIn: false,
  touch: 'mouse',
  view: 'fit',
  followWindow: true,
  hud: false,
};

startViewer();

async function startViewer() {
  await Promise.race([initLanguage(), new Promise((resolve) => setTimeout(resolve, 300))]);
  const urlParams = new URLSearchParams(location.search);
  const codecQuery = urlParams.get('codec')?.toLowerCase();
  const extendMode = urlParams.get('extend') === '1';
  const requestedDisplay = urlParams.get('display');
  const debugCodec = codecQuery === 'h264' ? 'H264' : codecQuery === 'h265' ? 'H265' : 'auto';
  document.body.classList.add('view-mode');
  const video = $('screen');
  const touchViewer =
    matchMedia('(pointer: coarse)').matches ||
    (navigator.maxTouchPoints > 0 && matchMedia('(max-width: 1024px)').matches && !matchMedia('(pointer: fine)').matches);
  const phoneViewer = touchViewer && Math.min(screen.width, screen.height) < 600;
  document.body.classList.toggle('touch-mode', touchViewer);
  $('viewer').hidden = false;
  $('viewer').classList.remove('booting');
  const stage = $('stage');
  const toolbar = $('toolbar');
  const panel = $('panel');
  let host, display, prefs, input, panels, transfer, displaySwitcher, session, overlay, hostCursor, windowScheduler;
  let hideTimer;
  let viewerHz = 60;
  let probeInFlight = false;
  let reprobeQueued = false;
  let selectionGeneration = 0;

  const getHost = () => host;
  const getDisplay = () => display;
  const syncCursorBaked = () => {
    stage.classList.toggle('cursor-baked', !touchViewer && Boolean(display?.cursorBaked));
  };
  const setDisplay = (next) => {
    const renumbered = display?.isVirtual && next?.isVirtual && display.id !== next.id;
    display = next;
    if (renumbered) {
      save();
      writeStorage('localStorage', 'tailremote.lastDisplay', display.id);
      history.replaceState(null, '', resolveUrl('/display/' + encodeURIComponent(display.id)) + location.search);
    }
    syncCursorBaked();
    displaySwitcher?.refresh();
    windowScheduler?.refresh();
  };
  const getPrefs = () => prefs;
  let swapCtrlCmd = readStorage('localStorage', 'tailremote.swapCtrlCmd') === '1';
  const getSwapCtrlCmd = () => swapCtrlCmd;
  const setSwapCtrlCmd = (enabled) => {
    swapCtrlCmd = Boolean(enabled);
    writeStorage('localStorage', 'tailremote.swapCtrlCmd', swapCtrlCmd ? '1' : '0');
    input?.releaseAll?.();
  };
  const getCurrent = () => session?.current;
  let retryDesktop;
  const beginSelection = () => {
    clearTimeout(retryDesktop);
    return ++selectionGeneration;
  };
  const getSelectionGeneration = () => selectionGeneration;
  const isSelectionCurrent = (generation) => generation === selectionGeneration;

  function hostRefreshTier() {
    const rawHost = Number(display?.refreshRate) || 60;
    return rawHost >= 110 ? 120 : rawHost >= 82 ? 90 : 60;
  }
  function streamMode(p = prefs) {
    const dataSaver = Boolean(p?.dataSaver);
    return {
      fps: dataSaver ? 30 : Math.min(hostRefreshTier(), viewerHz),
      ...(host?.supportsQualityMode ? { dataSaver } : { updateBitrate: true, maxBitrateMbps: dataSaver ? 3 : null }),
    };
  }

  let streamQueue = Promise.resolve();

  function enqueueStreamUpdate(cur, run) {
    const next = streamQueue.then(async () => {
      if (getCurrent() !== cur) return;
      await run();
    });
    streamQueue = next.catch(() => {});
    return streamQueue;
  }

  function applyViewerFps() {
    const cur = getCurrent();
    if (!cur?.id || !prefs || cur.switching) return;
    const mode = streamMode(prefs);
    if (cur.fps === mode.fps || cur.pendingFps === mode.fps) return;
    const targetFps = mode.fps;
    cur.pendingFps = targetFps;
    enqueueStreamUpdate(cur, async () => {
      let sentFps = targetFps;
      try {
        if (!cur.id || !prefs || cur.switching) return;
        const latest = streamMode(prefs);
        if (cur.fps === latest.fps) return;
        sentFps = latest.fps;
        cur.pendingFps = sentFps;
        await api('/api/sessions/' + encodeURIComponent(cur.id) + '/stream', 'POST', {
          ...latest,
        });
        if (getCurrent() === cur && prefs && streamMode(prefs).fps === sentFps) cur.fps = sentFps;
      } catch {} finally {
        if (cur.pendingFps === sentFps || cur.pendingFps === targetFps) cur.pendingFps = null;
      }
    });
  }

  function canReprobeViewerHz() {
    return (
      document.visibilityState === 'visible' &&
      Boolean(display && prefs) &&
      !prefs.dataSaver &&
      viewerHz < hostRefreshTier()
    );
  }

  function applyMeasuredHz(hz) {
    if (hz <= viewerHz) return;
    viewerHz = hz;
    if (!display || !prefs) return;
    const prevFps = prefs.fps;
    const nextFps = streamMode(prefs).fps;
    prefs.fps = nextFps;
    refreshBadges();
    if (nextFps !== prevFps) {
      save();
      applyViewerFps();
    }
  }

  function probeViewerHz(startup = false) {
    if (!startup && !canReprobeViewerHz()) return;
    if (probeInFlight) {
      if (!startup) reprobeQueued = true;
      return;
    }
    probeInFlight = true;
    measureViewerHz()
      .then(applyMeasuredHz)
      .finally(() => {
        probeInFlight = false;
        if (reprobeQueued) {
          reprobeQueued = false;
          probeViewerHz();
        }
      });
  }

  function syncViewerRefresh() {
    applyViewerFps();
    probeViewerHz();
  }

  probeViewerHz(true);

  const prefKey = (id = display.id) => 'tailremote.display.' + id;
  function savedDisplayPrefs(id) {
    try {
      const value = JSON.parse(readStorage('localStorage', prefKey(id)) || '{}');
      if (value && typeof value === 'object') return value;
    } catch {}
    return {};
  }
  function save() {
    if (!display || !prefs) return;
    writeStorage('localStorage', prefKey(), JSON.stringify(Object.fromEntries(Object.entries(prefs).filter(([key]) => key !== 'codec'))));
  }
  const setLabel = (id, text) => {
    const el = $(id);
    const label = el.querySelector('.btnLabel');
    if (label) label.textContent = text;
    else el.textContent = text;
  };

  function refreshBadges() {
    if (!display || !prefs) return;
    const isWin = host?.platform === 'windows';
    const target = display.resizeOnOffer || (display.isVirtual && (isWin || host?.kwinVirtual))
      ? virtualTarget(host) : viewerMatchTarget(host?.platform);
    const curW = isWin ? (display.pixelWidth || display.width) : display.width;
    const curH = isWin ? (display.pixelHeight || display.height) : display.height;
    const mismatch = !phoneViewer && (curW !== target.width || curH !== target.height);
    $('displayMismatchDot').hidden = !mismatch;
    setLabel('qualityButton', prefs.dataSaver ? t('panel.dataSaver') : t('panel.auto'));
    $('qualityButton').title = t('toolbar.streamTitle');
  }

  function restoreStageFocus(expectedEl) {
    if (panel.open || !$('connection').hidden) return;
    const active = document.activeElement;
    if (
      !active ||
      active === document.body ||
      active === document.documentElement ||
      (expectedEl && (active === expectedEl || expectedEl.contains?.(active)))
    ) {
      stage.focus({ preventScroll: true });
    }
  }

  function refreshSound() {
    if (!prefs) return;
    const active = prefs.audio && !video.muted;
    setLabel('sound', t('toolbar.sound'));
    $('sound').setAttribute('aria-pressed', String(active));
    $('sound').title = active ? t('toolbar.mute') : t('toolbar.unmute');
  }

  let privacyPollTimer = null;
  let privacyToggleInFlight = false;

  function refreshPrivacy() {
    const btn = $('privacyButton');
    if (!btn) return;
    const supported = Boolean(host?.privacyScreenSupported);
    btn.hidden = !supported;
    if (!supported) return;
    const active = Boolean(host?.privacyScreen);
    setLabel('privacyButton', t('toolbar.privacy'));
    btn.setAttribute('aria-pressed', String(active));
    btn.title = active ? t('toolbar.privacyOn') : t('toolbar.privacyOff');
  }

  function startPrivacyPoll() {
    if (privacyPollTimer || !host?.privacyScreenSupported) return;
    privacyPollTimer = setInterval(async () => {
      if (privacyToggleInFlight || document.hidden || !host?.privacyScreenSupported || !getCurrent()?.id) return;
      try {
        const res = await api('/api/privacy-screen');
        if (privacyToggleInFlight || !host) return;
        const next = Boolean(res?.enabled);
        const prev = Boolean(host.privacyScreen);
        if (next !== prev) {
          host.privacyScreen = next;
          refreshPrivacy();
          if (!next && res?.reason === 'local_exit') {
            transfer?.showToast?.(t('privacy.localExitedToast'), 3800);
          }
        }
      } catch {
        // Ignore transient poll errors while reconnecting.
      }
    }, 3000);
  }

  function stopPrivacyPoll() {
    if (privacyPollTimer) {
      clearInterval(privacyPollTimer);
      privacyPollTimer = null;
    }
  }

  const privacyBtn = $('privacyButton');
  if (privacyBtn) {
    privacyBtn.onclick = async () => {
      if (!host?.privacyScreenSupported || privacyBtn.disabled) return;
      const enable = !host.privacyScreen;
      privacyBtn.disabled = true;
      privacyToggleInFlight = true;
      try {
        const res = await api('/api/privacy-screen', 'POST', { enabled: enable });
        host.privacyScreen = Boolean(res?.enabled);
        refreshPrivacy();
        transfer?.showToast?.(t(host.privacyScreen ? 'privacy.enabledToast' : 'privacy.disabledToast'), 2600);
      } catch (error) {
        transfer?.showToast?.(error?.message || t('privacy.failed'), 3200);
      } finally {
        privacyToggleInFlight = false;
        privacyBtn.disabled = false;
        restoreStageFocus(privacyBtn);
      }
    };
  }

  $('sound').onclick = async () => {
    const activeSession = getCurrent();
    if (!prefs || !activeSession?.id) return;
    const enable = !(prefs.audio && !video.muted);
    prefs.audioOptIn = true;
    prefs.audio = enable;
    save();
    video.muted = !enable;
    refreshSound();
    if (!enable) {
      restoreStageFocus($('sound'));
      return;
    }
    const sound = $('sound');
    sound.title = t('toolbar.sound');
    const playing = video.play().then(() => null, (error) => error);
    try {
      if (!activeSession.audio) {
        sound.disabled = true;
        activeSession.pc.addTransceiver('audio', { direction: 'recvonly' });
        await setAudioOffer(activeSession.pc);
        const answer = await api('/api/sessions/' + encodeURIComponent(activeSession.id) + '/audio', 'POST', {
          sdp: activeSession.pc.localDescription.sdp,
        });
        if (getCurrent() !== activeSession) return;
        await activeSession.pc.setRemoteDescription({ type: 'answer', sdp: answer.sdp });
        activeSession.audio = true;
      }
      const playbackError = await playing;
      if (playbackError) throw playbackError;
    } catch (error) {
      if (getCurrent() !== activeSession) return;
      video.muted = true;
      prefs.audio = false;
      save();
      refreshSound();
      sound.title = t('toolbar.unmute');
    } finally {
      if (getCurrent() === activeSession) sound.disabled = false;
      restoreStageFocus(sound);
    }
  };

  // Hide the toolbar fullscreen toggle in macOS standalone --app= windows; keep it on Windows.
  const isMacClient = /Mac/i.test(navigator.platform || navigator.userAgent) && !/iPhone|iPad|iPod/i.test(navigator.userAgent);
  const isMacStandalone = () =>
    isMacClient &&
    window.matchMedia('(display-mode: standalone), (display-mode: minimal-ui), (display-mode: window-controls-overlay)').matches;
  const isOsFullscreen = () =>
    !document.fullscreenElement &&
    (window.matchMedia('(display-mode: fullscreen)').matches ||
      (window.innerWidth >= screen.width - 2 && window.innerHeight >= screen.availHeight - 2));
  const scheduleVirtualResize = virtualResizeController({
    current() {
      const active = getCurrent();
      if (!(display?.isVirtual || display?.resizeOnOffer) || !active?.id || active.pc?.connectionState !== 'connected' ||
          document.hidden || window.innerWidth < 240 || window.innerHeight < 240 ||
          document.activeElement === $('softKeyboard') || !prefs?.followWindow || prefs.view === 'actual') return null;
      return { id: display.id, sessionID: active.id, generation: selectionGeneration,
        touchViewer, dataSaver: Boolean(prefs.dataSaver) };
    },
    changed(updated, liveResize) {
      if (liveResize) {
        const active = getCurrent();
        active.desktopTarget = liveResize.target;
        active.offerMaxSize = liveResize.maxSize;
      }
      host.displays = host.displays.map(d => d.id === display.id ? updated : d);
      setDisplay(updated);
      refreshBadges();
      panels?.syncDisplay?.(updated);
      if (!touchViewer) zoom.setViewMode(prefs.view);
      if (session.hdrChanged() || updated.reconnectRequired || !sameOfferMaxSize(getCurrent()?.offerMaxSize,
          resolveOfferMaxSize(touchViewer, updated, Boolean(prefs?.dataSaver)))) session.connect();
      else getCurrent()?.sendRaw?.('request-keyframe');
    },
    failed(error) { transfer?.showToast?.(error.message, 4000); },
  });
  const syncFullscreenButton = () => {
    const active = Boolean(document.fullscreenElement);
    const hideFull = !document.fullscreenEnabled || isMacStandalone() || (!active && isOsFullscreen());
    setLabel('full', active ? t('toolbar.exitFullscreen') : t('toolbar.fullscreen'));
    $('full').dataset.fullscreen = String(active);
    $('full').hidden = hideFull;
    const prev = $('full').previousElementSibling;
    if (prev?.classList.contains('divider')) prev.hidden = hideFull;
  };
  document.addEventListener('fullscreenchange', () => {
    const active = Boolean(document.fullscreenElement);
    syncFullscreenButton();
    refreshBadges();
    scheduleVirtualResize();
    if (active) navigator.keyboard?.lock?.()?.catch?.(() => {});
    else {
      navigator.keyboard?.unlock?.();
      input?.releaseAll?.();
    }
  });
  const onViewportChange = () => {
    scheduleVirtualResize();
    syncFullscreenButton();
    refreshBadges();
  };
  window.addEventListener('resize', onViewportChange);
  // Moving a window between displays can change scale without changing CSS size.
  function watchScale() {
    matchMedia('(resolution: ' + window.devicePixelRatio + 'dppx)').addEventListener('change', () => {
      watchScale();
      onViewportChange();
    }, { once: true });
  }
  watchScale();
  document.addEventListener('visibilitychange', scheduleVirtualResize);
  screen?.orientation?.addEventListener?.('change', onViewportChange);
  syncFullscreenButton();
  $('full').onclick = async () => {
    if (document.fullscreenElement) await document.exitFullscreen();
    else if (!isMacStandalone() && !isOsFullscreen()) await $('viewer').requestFullscreen();
    stage.focus({ preventScroll: true });
  };

  let hasPlayedFirstFrame = false;
  let initialHideUntil = 0;
  let toolbarPinned = readStorage('localStorage', 'tailremote.pinBar') === '1';
  function refreshPin() {
    const btn = $('pinBarButton');
    btn.setAttribute('aria-pressed', String(toolbarPinned));
    btn.title = toolbarPinned ? t('toolbar.unpinTitle') : t('toolbar.pinTitle');
    if (toolbarPinned) {
      clearTimeout(hideTimer);
      toolbar.classList.remove('collapsed');
      $('revealBar').classList.remove('visible');
    } else {
      scheduleHide();
    }
  }
  $('pinBarButton').onclick = () => {
    toolbarPinned = !toolbarPinned;
    writeStorage('localStorage', 'tailremote.pinBar', toolbarPinned ? '1' : '0');
    refreshPin();
    restoreStageFocus($('pinBarButton'));
  };
  function reveal(delay = 2400) {
    toolbar.classList.remove('collapsed');
    $('revealBar').classList.remove('visible');
    scheduleHide(delay);
  }
  function canCollapse() {
    return hasPlayedFirstFrame && !toolbarPinned && !panel.open && $('connection').hidden &&
      !$('viewer').classList.contains('bar-dragging');
  }
  function collapse() {
    clearTimeout(hideTimer);
    if (!canCollapse()) return;
    toolbar.classList.add('collapsed');
    $('revealBar').classList.add('visible');
  }
  function scheduleHide(delay = 2400) {
    clearTimeout(hideTimer);
    if (!canCollapse()) return;
    const baseMs = typeof delay === 'number' ? delay : 2400;
    const waitMs = Math.max(baseMs, initialHideUntil - performance.now());
    hideTimer = setTimeout(() => {
      if (toolbarPinned || toolbar.matches(':focus-within') || panel.open) return;
      collapse();
    }, waitMs);
  }
  refreshPin();

  function showNoDisplay(status) {
    const message = status.desktopSessionUnavailable
      ? t(status.runningAsRoot ? 'conn.desktopRoot' : 'conn.desktopUnavailable')
      : t('conn.noDisplay');
    overlay.showConnection(message, true);
    $('addVirtualButton').hidden = status.virtualDisplays === false;
  }

  function waitForWindowsDesktop(status, generation) {
    if (status.platform !== 'windows') return false;
    const disconnected = status.sessionDisconnected ||
      (status.displays?.length === 1 && status.displays[0].id === 'WinDisc');
    const locked = Boolean(status.sessionLocked && !status.remoteUnlock);
    if (!disconnected && !locked) return false;
    overlay.showConnection(t(disconnected ? 'conn.sessionDisconnected' : 'conn.windowsLocked'), true);
    retryDesktop = setTimeout(() => {
      if (isSelectionCurrent(generation)) load();
    }, 4000);
    return true;
  }

  function onWindowsUnavailable(disconnected) {
    const generation = beginSelection();
    session.setSuppressAutoReconnect(true);
    session.stopSession();
    waitForWindowsDesktop({
      platform: 'windows', sessionDisconnected: disconnected, sessionLocked: !disconnected,
    }, generation);
  }

  async function load(opts = {}) {
    const { autoCreate = true, statusRetries = 0, displayRetries = 0 } =
      typeof opts === 'object' && opts ? opts : {};
    const generation = beginSelection();
    panels?.closePanel();
    session.stopSession();
    display = null;
    syncCursorBaked();
    displaySwitcher?.refresh();
    prefs = null;
    session.setSuppressAutoReconnect(true);
    let waitingForStatus = true;
    try {
      const status = await api('/api/status');
      waitingForStatus = false;
      if (!isSelectionCurrent(generation)) return;
      host = status;
      if (waitForWindowsDesktop(host, generation)) return;
      if (host.sessionLocked && !host.remoteUnlock) { overlay.showLocked(); return; }
      if (host.sameDevice) {
        overlay.showConnection(t('conn.sameDevice'), true);
        $('reconnect').hidden = true;
        return;
      }
      const relPath = location.pathname.startsWith(BASE_PATH)
        ? location.pathname.slice(BASE_PATH.length)
        : location.pathname.replace(/^\/+/, '');
      const routeParts = relPath.split('/');
      const routeID =
        routeParts[0] === 'display'
          ? decodeURIComponent(routeParts[1] || '')
          : null;
      let next = null;
      if (requestedDisplay === 'virtual') {
        next = host.displays.find((d) => d.isVirtual) || null;
        if (!next && autoCreate && !virtualDisplayBlocker(host)) {
          await addVirtual(generation, true);
          return;
        }
      } else if (requestedDisplay) {
        next = host.displays.find((d) => d.id === requestedDisplay) || null;
      }
      const id = routeID ?? readStorage('localStorage', 'tailremote.lastDisplay');
      next ??= host.displays.find((d) => d.id === id);
      const fellBackFromRoute = Boolean(routeID && !next);
      next ??= host.displays.find((d) => d.primary) || host.displays[0];
      if (!host.screenRecording && host.platform === 'macos')
        throw new Error(t('conn.needScreenPerm'));
      if (!next) {
        if (host.desktopSessionUnavailable) return showNoDisplay(host);
        const blocker = virtualDisplayBlocker(host);
        // The console service may still be preparing its display at boot.
        // Only poll status until it is ready to accept a single creation request.
        if (blocker === 'conn.driverMissing' && host.remoteUnlock && autoCreate && displayRetries < 15) {
          overlay.showConnection(t('conn.creatingDisplay'));
          $('addVirtualButton').hidden = true;
          retryDesktop = setTimeout(() => {
            if (isSelectionCurrent(generation)) load({ displayRetries: displayRetries + 1 });
          }, 2000);
          return;
        }
        if (!blocker && autoCreate) {
          await addVirtual(generation, true);
          return;
        }
        overlay.showConnection(t(blocker || 'conn.noDisplay'), true);
        $('addVirtualButton').hidden = Boolean(blocker);
        return;
      }
      if (fellBackFromRoute) {
        history.replaceState(null, '', resolveUrl('/display/' + encodeURIComponent(next.id)));
      }
      await selectDisplay(next, false, generation);
    } catch (error) {
      if (!isSelectionCurrent(generation)) return;
      if (error.status === 401 || error.authRequired) {
        overlay.showAuth(visit === true);
        return;
      }
      // Retry only a read. Replaying an offer or a virtual display request can
      // create a second screen. A manual selection cancels this timer.
      if (waitingForStatus && statusRetries < 3 &&
          ([502, 503, 504].includes(error.status) || error.cause instanceof TypeError || /deadline has elapsed/i.test(error.detail || error.message))) {
        overlay.showConnection(t('conn.statusRetry'), true);
        retryDesktop = setTimeout(() => {
          if (isSelectionCurrent(generation)) load({ autoCreate, displayRetries, statusRetries: statusRetries + 1 });
        }, 1000 * (2 ** statusRetries));
        return;
      }
      const isPrereq = error.message === t('conn.needScreenPerm') || error.message === t('conn.displayGone');
      if (isPrereq) overlay.showConnection(error.message, true);
      else overlay.showConnection(t('conn.failed'), true, { context: 'Web Viewer status', error: error.detail || error.message || String(error) });
    }
  }

  async function selectDisplay(next, push, generation = beginSelection(), matchViewer = true) {
    if (!isSelectionCurrent(generation)) return;
    const saved = savedDisplayPrefs(next.id);
    if (next.isVirtual && matchViewer && !phoneViewer && !host.connections &&
        saved.followWindow !== false && saved.view !== 'actual' && !document.hidden &&
        (host.virtualDisplayModes ?? host.displayModes) !== false) {
      const isWin = host.platform === 'windows';
      const target = virtualTarget(host);
      const curW = isWin ? (next.pixelWidth || next.width) : next.width;
      const curH = isWin ? (next.pixelHeight || next.height) : next.height;
      const curHiDPI = !isWin && (next.pixelWidth || next.width) > next.width;
      if (curW !== target.width || curH !== target.height || curHiDPI !== target.hiDPI) {
        try {
          const updated = await api('/api/displays/' + encodeURIComponent(next.id) + '/mode', 'POST', target);
          if (!isSelectionCurrent(generation)) return;
          host.displays = host.displays.map(d => d.id === next.id ? updated : d);
          next = updated;
        } catch {
          // Keep current virtual mode if the host cannot apply this geometry.
        }
      }
    }
    if (!isSelectionCurrent(generation)) return;
    const prevSession = getCurrent();
    const prevCodec = prefs?.codec;
    display = next;
    syncCursorBaked();
    prefs = Object.fromEntries(Object.entries(DEFAULTS).map(([key, value]) => [key, saved[key] ?? value]));
    // Before the muted default, saved audio=true meant the old implicit default.
    // Require an explicit toolbar action before restoring remote sound.
    prefs.audioOptIn = saved.audioOptIn === true;
    prefs.audio = prefs.audioOptIn && saved.audio === true;
    video.muted = !prefs.audio;
    if (saved.dataSaver === undefined) {
      const oldBitrate = String(saved.maxBitrate ?? '');
      prefs.dataSaver = oldBitrate === '1' || oldBitrate === '6' || (typeof saved.fps === 'number' && saved.fps <= 30);
    } else {
      prefs.dataSaver = Boolean(prefs.dataSaver);
    }
    prefs.codec = debugCodec;
    prefs.fps = streamMode(prefs).fps;
    const hostCodecs = Array.isArray(host.codecs) ? host.codecs : [];
    if (prefs.codec !== 'auto' && !hostCodecs.includes(prefs.codec)) prefs.codec = 'auto';
    save();
    writeStorage('localStorage', 'tailremote.lastDisplay', display.id);
    const displayPath = resolveUrl('/display/' + encodeURIComponent(display.id));
    const path = displayPath + location.search;
    if (push) history.pushState(null, '', path);
    else if (location.pathname !== displayPath) history.replaceState(null, '', path);
    document.title =
      host.displays.length > 1
        ? host.name + ' · ' + display.name + ' · TailRemote'
        : host.name + ' · TailRemote';
    if (!touchViewer) zoom.setViewMode(prefs.view);
    setLabel('displayButton', display.name);
    $('displayButton').title = t('toolbar.displayTitle');
    displaySwitcher?.refresh();
    refreshBadges();
    refreshTouchMode();
    refreshSound();
    refreshPrivacy();
    overlay.resetWeakNetworkDetector();
    overlay.refreshHud();
    const canSeamlessSwitch = () =>
      prevSession?.id &&
      getCurrent() === prevSession &&
      prevSession.pc?.connectionState === 'connected' &&
      prevCodec === prefs.codec &&
      !session.hdrChanged() &&
      !(prefs.audio && !prevSession.audio) &&
      sameOfferMaxSize(prevSession.offerMaxSize, resolveOfferMaxSize(touchViewer, display, Boolean(prefs.dataSaver)));
    if (canSeamlessSwitch()) {
      try {
        while (prevSession.switching) {
          await prevSession.switching;
          if (!isSelectionCurrent(generation) || getCurrent() !== prevSession) return;
        }
        await streamQueue;
        if (!isSelectionCurrent(generation) || getCurrent() !== prevSession) return;
        if (canSeamlessSwitch()) {
          const mode = streamMode(prefs);
          const switchReq = api('/api/sessions/' + encodeURIComponent(prevSession.id) + '/display', 'POST', {
            displayId: display.id,
            ...mode,
            showCursor: touchViewer && prefs.touch === 'touch',
          });
          prevSession.switching = switchReq.catch(() => {});
          try {
            await switchReq;
          } finally {
            if (prevSession.switching) prevSession.switching = null;
          }
          if (!isSelectionCurrent(generation) || getCurrent() !== prevSession) return;
          prevSession.fps = mode.fps;
          applyViewerFps();
          overlay.refreshHud();
          session.claimTab(display.id);
          if (display.isVirtual || display.resizeOnOffer) scheduleVirtualResize();
          if (overlay.clearPlaybackResume?.() || prevSession.isPlaybackBlocked?.()) {
            overlay.showConnection(host?.name ? t('conn.connectingTo', { name: host.name }) : t('conn.connecting'), false);
            overlay.startSlowConnectDiag(prevSession);
          }
          prevSession.applyAudio?.();
          prevSession.sendRaw?.('request-keyframe');
          return;
        }
      } catch {
        if (!isSelectionCurrent(generation)) return;
      }
    }
    session.stopSession();
    await session.connect();
  }

  function createDisplayConfigHandler(activeSession) {
    return async () => {
      if (getCurrent() !== activeSession) return;
      const gen = selectionGeneration;
      try {
        const status = await api('/api/status');
        if (getCurrent() !== activeSession || !isSelectionCurrent(gen)) return;
        host = status;
        if (status.platform === 'windows' && (status.sessionDisconnected || (status.sessionLocked && !status.remoteUnlock))) {
          await load();
          return;
        }
        const next = display ? status.displays.find((d) => d.id === display.id) : null;
        if (next) {
          await selectDisplay(next, false, beginSelection(), false);
        } else if (extendMode && display?.isVirtual) {
          session.setSuppressAutoReconnect(true);
          session.stopSession();
          overlay.showConnection(t('conn.displayGone'), true);
          try { window.close(); } catch {}
          return;
        } else {
          const fallback = status.displays.find((d) => d.primary) || status.displays[0];
          if (fallback) {
            history.replaceState(null, '', resolveUrl('/display/' + encodeURIComponent(fallback.id)));
            await selectDisplay(fallback, false, beginSelection(), false);
          } else {
            const autoCreate = !display?.isVirtual;
            panels?.closePanel();
            session.stopSession();
            display = null;
            syncCursorBaked();
            displaySwitcher?.refresh();
            prefs = null;
            session.setSuppressAutoReconnect(true);
            if (autoCreate) await load();
            else showNoDisplay(status);
          }
        }
      } catch (err) {
        if (getCurrent() === activeSession && isSelectionCurrent(gen)) {
          overlay.showConnection(t('conn.failed'), true, { context: 'Display refresh', error: err.detail || err.message || String(err) });
        }
      }
    };
  }

  session = initSession({
    getOfferFps: hostRefreshTier,
    touchViewer,
    extendMode,
    getHost,
    getDisplay,
    getPrefs,
    refreshSound,
    scheduleHide,
    onFirstFrame: () => {
      // A second drag may have finished while the new peer connection was opening.
      const sent = getCurrent()?.desktopTarget;
      if ((display?.isVirtual || display?.resizeOnOffer) && sent) {
        const target = virtualTarget(host);
        if (target.width !== sent.width || target.height !== sent.height) scheduleVirtualResize();
      }
      if (!hasPlayedFirstFrame) {
        hasPlayedFirstFrame = true;
        initialHideUntil = performance.now() + 2800;
        reveal(2800);
        windowScheduler?.maybeShowOnboardingHint();
      } else {
        scheduleHide();
        if (display?.isVirtual) windowScheduler?.maybeShowOnboardingHint();
      }
    },
    onVideoPlaying: syncViewerRefresh,
    onDisplayChange: createDisplayConfigHandler,
    onSessionReady: (answer) => {
      applyViewerFps();
      if (host?.privacyScreenSupported) {
        const prev = Boolean(host.privacyScreen);
        if (typeof answer?.privacyScreen === 'boolean') {
          host.privacyScreen = answer.privacyScreen;
          refreshPrivacy();
          if (host.privacyScreen && !prev) {
            transfer?.showToast?.(t('privacy.autoEnabledToast'), 3200);
          }
        }
        startPrivacyPoll();
      }
    },
    onWindowsUnavailable,
    getInput: () => input,
    getTransfer: () => transfer,
    getOverlay: () => overlay,
    getHostCursor: () => hostCursor,
  });
  overlay = initOverlay({
    onWindowsUnavailable,
    getHost,
    getPrefs,
    getPanels: () => panels,
    getTransfer: () => transfer,
    session,
    reveal,
    load,
  });

  $('revealBar').onclick = (e) => {
    reveal();
    if (e?.detail > 0) restoreStageFocus($('revealBar'));
  };
  $('switchDirection').onclick = () => session.connect(true);
  $('keepDirection').onclick = () => overlay.showConnection(t('conn.kept'), true);
  $('reconnect').onclick = () => load(true);
  $('dataSaverButton').onclick = () => {
    if (!display || !prefs) return;
    session.resetStartupRecovery();
    prefs.dataSaver = true;
    prefs.fps = streamMode(prefs).fps;
    save();
    refreshBadges();
    session.connect();
  };
  $('fallbackH264Button').onclick = () => {
    if (!display || !prefs) return;
    session.resetStartupRecovery();
    session.resetHevcAutoFallback();
    prefs.codec = 'H264';
    save();
    refreshBadges();
    session.connect();
  };
  $('addVirtualButton').onclick = () => addVirtual(beginSelection(), false);
  async function addVirtual(generation, automatic) {
    const button = $('addVirtualButton');
    button.disabled = true;
    overlay.showConnection(t('conn.creatingDisplay'));
    try {
      const created = await createVirtualDisplay(host, true);
      if (!isSelectionCurrent(generation)) return;
      host.displays = [created];
      await selectDisplay(created, !automatic, generation, false);
    } catch (error) {
      if (!isSelectionCurrent(generation)) return;
      if (error.status === 409) {
        // A second viewer may still be waiting for WindowServer to publish.
        for (let attempt = 0; attempt < 6; attempt++) {
          await new Promise((resolve) => setTimeout(resolve, 250));
          if (!isSelectionCurrent(generation)) return;
          const latest = await api('/api/status').catch(() => null);
          if (!isSelectionCurrent(generation)) return;
          if (!latest) break;
          if (waitForWindowsDesktop(latest, generation)) return;
          const existing = latest.displays.find((d) => d.primary) || latest.displays[0];
          if (existing) {
            host = latest;
            await selectDisplay(existing, false, generation, false);
            return;
          }
        }
      }
      if (error.status === 412) overlay.showConnection(error.message, true);
      else overlay.showConnection(t('conn.failed'), true, { context: 'Add virtual display', error: error.detail || error.message || String(error) });
      button.hidden = error.status === 412;
    } finally {
      button.disabled = false;
    }
  }
  toolbar.onpointerenter = () => clearTimeout(hideTimer);
  toolbar.onpointerleave = () => scheduleHide();
  toolbar.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && !panel.open) {
      e.preventDefault();
      stage.focus({ preventScroll: true });
      collapse();
    }
  });
  stage.addEventListener('pointerdown', () => {
    if (!toolbar.classList.contains('collapsed') && !panel.open) collapse();
  });

  const zoom = touchViewer ? createZoom(stage, video) : createDesktopView(stage, video, $('desktopExtent'), () => (
    display && display.width > 0 ? display.pixelWidth / display.width : 1
  ));
  // [CraniBox] Host physical mouse pointer overlay for extended/virtual displays.
  hostCursor = createHostCursorOverlay({ stage, zoom });
  transfer = installTransfer({
    stage,
    zoom,
    getCurrent,
    getDisplay,
    getHostName: () => host?.name || 'host',
    restoreStageFocus,
  });
  input = installInput({
    zoom,
    touchViewer,
    stage,
    touchCursor: $('touchCursor'),
    softKeyboard: $('softKeyboard'),
    mode: () => (prefs?.touch === 'direct' ? 'direct' : 'mouse'),
    getHost,
    getSwapCtrlCmd,
    send: (data) => getCurrent()?.sendInput(data) ?? false,
    cancelPending: () => getCurrent()?.sendInput.cancelPending?.(),
    onBeforePaste: transfer.syncClipboardBeforePaste,
    onRemoteClipboardAction: transfer.noteRemoteClipboardAction,
    hasNativeClipboard: transfer.hasNativeClipboard,
  });
  panels = installPanels({
    panel,
    toolbar,
    zoom,
    touchViewer,
    input,
    getHost,
    setHost: (next) => {
      host = next;
      displaySwitcher?.refresh();
    },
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
    connect: session.connect,
    scheduleVirtualResize,
    hdrChanged: session.hdrChanged,
    onHdrChange: session.onHdrChange,
    load,
    refreshBadges,
    refreshHud: overlay.refreshHud,
    onDataSaverDisabled: syncViewerRefresh,
    subscribeRtcStats: overlay.subscribeRtcStats,
    getLatestRtcStats: overlay.getLatestRtcStats,
    scheduleHide,
    clearHideTimer: () => clearTimeout(hideTimer),
    showToast: (msg, ms) => transfer.showToast(msg, ms),
    restoreStageFocus,
  });
  displaySwitcher = installDisplaySwitcher({
    toolbar,
    container: $('displaySwitcher'),
    items: $('displaySwitcherItems'),
    moreButton: $('displayMoreButton'),
    getHost,
    getDisplay,
    phoneViewer,
    onSelectDisplay: (nextDisplay) => selectDisplay(nextDisplay, true),
    onOpenPanel: (trigger) => panels.openDisplayPanel(trigger),
    onClosePanel: () => panels.closePanel(),
    restoreStageFocus,
    getMoreLabel: () => t('toolbar.displayTitle'),
  });
  // [CraniBox] Multi-screen window scheduler & onboarding hint.
  windowScheduler = installWindowScheduler({
    toolbar,
    button: $('windowMoveButton'),
    stage,
    openPanel: (...args) => panels.openPanel(...args),
    closePanel: () => panels.closePanel(),
    getPanelContent: () => panels.getPanelContent(),
    getHost,
    getDisplay,
    getCurrent,
    selectDisplay,
    input,
    showToast: (msg, ms) => transfer?.showToast?.(msg, ms),
    restoreStageFocus,
  });
  const { refreshTouchMode } = installMobileUI({
    touchViewer,
    zoom,
    input,
    getHost,
    getPrefs,
    save,
    closePanel: panels.closePanel,
    restoreStageFocus,
  });

  window.addEventListener('popstate', load);
  window.addEventListener('pagehide', () => {
    stopPrivacyPoll();
    beginSelection();
    session.retireOnPageHide();
  });
  window.addEventListener('pageshow', (event) => {
    if (event.persisted) load(true);
  });
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') syncViewerRefresh();
  });
  onLanguageChange(() => {
    if (display) {
      setLabel('displayButton', display.name);
      $('displayButton').title = t('toolbar.displayTitle');
    }
    displaySwitcher?.refresh();
    refreshBadges();
    if (prefs) refreshSound();
    refreshPrivacy();
    refreshPin();
    const activeFS = Boolean(document.fullscreenElement);
    setLabel('full', activeFS ? t('toolbar.exitFullscreen') : t('toolbar.fullscreen'));
    if (panel.open) panels.closePanel();
  });
  load(true);
}
