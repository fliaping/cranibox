import { t } from './i18n.js';

const $ = (id) => document.getElementById(id);

function el(tag, text, css) {
  const n = document.createElement(tag);
  if (text) n.textContent = text;
  if (css) n.className = css;
  return n;
}

export function installMobileUI({
  touchViewer,
  zoom,
  input,
  getHost,
  getPrefs,
  save,
  closePanel,
}) {
  const mouseDock = $('mouseDock');
  const dockKeyboard = $('dockKeyboard');
  const mouseButton = $('mouseButton');
  const keyBar = $('keyBar');
  const softKeyboard = $('softKeyboard');

  function refreshTouchMode() {
    if (!touchViewer) {
      mouseDock.hidden = true;
      if (dockKeyboard) dockKeyboard.hidden = true;
      return;
    }
    const prefs = getPrefs();
    if (!prefs) return;
    const mouseOn = prefs.touch !== 'direct';
    const kbOpen = !keyBar.hidden;
    mouseDock.hidden = !mouseOn || kbOpen;
    if (dockKeyboard) dockKeyboard.hidden = !mouseOn || kbOpen;
    mouseButton.setAttribute('aria-pressed', String(mouseOn));
    if (mouseOn) input.showCursor();
    else input.syncCursor();
  }

  mouseButton.onclick = () => {
    const prefs = getPrefs();
    if (!prefs) return;
    prefs.touch = prefs.touch === 'direct' ? 'trackpad' : 'direct';
    save();
    refreshTouchMode();
  };

  let draggingCount = 0;
  for (const btn of mouseDock.querySelectorAll('[data-mouse-btn]')) {
    const code = Number(btn.dataset.mouseBtn);
    let activeDrag = null;
    const release = (e) => {
      if (activeDrag && e?.pointerId != null && e.pointerId !== activeDrag.id) return;
      const wasMoved = Boolean(activeDrag?.moved);
      activeDrag = null;
      if (wasMoved) {
        draggingCount = Math.max(0, draggingCount - 1);
        if (draggingCount === 0) {
          mouseDock.classList.remove('dragging');
          mouseDock.style.setProperty('--dock-tx', '0px');
          mouseDock.style.setProperty('--dock-ty', '0px');
          mouseDock.style.transition = 'transform 0.28s cubic-bezier(0.22, 1, 0.36, 1)';
          mouseDock.style.transform = '';
        }
      }
      if (!btn.classList.contains('held')) return;
      btn.classList.remove('held');
      if (e?.pointerId != null && btn.hasPointerCapture?.(e.pointerId)) {
        btn.releasePointerCapture(e.pointerId);
      }
      input.mouseButtonUp(code);
    };
    btn.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      e.stopPropagation();
      if (activeDrag) return;
      btn.classList.add('held');
      try { btn.setPointerCapture?.(e.pointerId); } catch {}
      activeDrag = {
        id: e.pointerId,
        startX: e.clientX,
        startY: e.clientY,
        lastX: e.clientX,
        lastY: e.clientY,
        moved: false,
      };
      input.mouseButtonDown(code);
    });
    btn.addEventListener('pointermove', (e) => {
      if (!activeDrag || e.pointerId !== activeDrag.id) return;
      e.preventDefault();
      e.stopPropagation();
      const ox = e.clientX - activeDrag.startX;
      const oy = e.clientY - activeDrag.startY;
      if (!activeDrag.moved) {
        if (Math.hypot(ox, oy) < 3) return;
        activeDrag.moved = true;
        draggingCount += 1;
        mouseDock.classList.add('dragging');
      }
      const tx = (14 * Math.tanh(ox / 60)).toFixed(2);
      const ty = ((oy < 0 ? 6 : 2) * Math.tanh(oy / 50)).toFixed(2);
      mouseDock.style.setProperty('--dock-tx', tx + 'px');
      mouseDock.style.setProperty('--dock-ty', ty + 'px');
      mouseDock.style.transition = 'none';
      mouseDock.style.transform = `translate3d(calc(-50% + ${tx}px), ${ty}px, 0) scale(var(--dock-scale, 1))`;
      const dx = e.clientX - activeDrag.lastX;
      const dy = e.clientY - activeDrag.lastY;
      activeDrag.lastX = e.clientX;
      activeDrag.lastY = e.clientY;
      input.dragTrackpad(dx, dy);
    });
    btn.addEventListener('pointerup', release);
    btn.addEventListener('pointercancel', release);
    btn.addEventListener('lostpointercapture', release);
  }

  const mouseWheel = $('mouseWheel');
  if (mouseWheel) {
    let wheelDrag = null;
    let wheelOffset = 0;
    const tickWheelHold = (now) => {
      if (!wheelDrag) return;
      const dt = Math.min(0.05, Math.max(0, (now - wheelDrag.lastTickAt) / 1000));
      wheelDrag.lastTickAt = now;
      const offset = wheelDrag.currentY - wheelDrag.startY;
      const absOffset = Math.abs(offset);
      if (absOffset >= 20 && now - wheelDrag.lastMoveAt >= 280 && dt > 0) {
        const excess = Math.min(48, absOffset - 20);
        const speed = 110 + excess * 9;
        const step = Math.sign(offset) * speed * dt;
        wheelOffset = (wheelOffset + step * 0.45) % 600;
        mouseWheel.style.setProperty('--wheel-offset', wheelOffset.toFixed(1) + 'px');
        input.scroll(0, step);
      }
      wheelDrag.autoRaf = requestAnimationFrame(tickWheelHold);
    };
    const endWheel = (e, triggerTap) => {
      if (!wheelDrag || (e && wheelDrag.id !== e.pointerId)) return;
      const wasScrolled = wheelDrag.scrolled;
      if (wheelDrag.autoRaf) cancelAnimationFrame(wheelDrag.autoRaf);
      if (e?.pointerId != null && mouseWheel.hasPointerCapture?.(e.pointerId)) {
        mouseWheel.releasePointerCapture(e.pointerId);
      }
      mouseWheel.classList.remove('held', 'scrolling');
      wheelDrag = null;
      if (triggerTap && !wasScrolled) {
        input.mouseButtonDown(1);
        input.mouseButtonUp(1);
      }
    };
    mouseWheel.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      e.stopPropagation();
      try { mouseWheel.setPointerCapture?.(e.pointerId); } catch {}
      mouseWheel.classList.add('held');
      const now = performance.now();
      wheelDrag = {
        id: e.pointerId,
        startY: e.clientY,
        lastY: e.clientY,
        currentY: e.clientY,
        scrolled: false,
        lastMoveAt: now,
        lastTickAt: now,
        autoRaf: 0,
      };
    });
    mouseWheel.addEventListener('pointermove', (e) => {
      if (!wheelDrag || wheelDrag.id !== e.pointerId) return;
      e.preventDefault();
      e.stopPropagation();
      const dy = e.clientY - wheelDrag.lastY;
      wheelDrag.currentY = e.clientY;
      if (!wheelDrag.scrolled) {
        if (Math.abs(e.clientY - wheelDrag.startY) < 4) return;
        wheelDrag.scrolled = true;
        mouseWheel.classList.remove('held');
        mouseWheel.classList.add('scrolling');
        wheelDrag.lastTickAt = performance.now();
        wheelDrag.autoRaf = requestAnimationFrame(tickWheelHold);
      }
      if (Math.abs(dy) >= 0.5) {
        wheelDrag.lastMoveAt = performance.now();
      }
      wheelDrag.lastY = e.clientY;
      wheelOffset = (wheelOffset + dy) % 600;
      mouseWheel.style.setProperty('--wheel-offset', wheelOffset.toFixed(1) + 'px');
      input.scroll(0, dy * 2.2);
    });
    mouseWheel.addEventListener('pointerup', (e) => endWheel(e, true));
    mouseWheel.addEventListener('pointercancel', (e) => endWheel(e, false));
    mouseWheel.addEventListener('lostpointercapture', (e) => endWheel(e, false));
  }

  function syncKeyBarPosition() {
    if (window.scrollY !== 0 || window.scrollX !== 0) window.scrollTo(0, 0);
    const vv = window.visualViewport;
    const kbOffset = vv ? Math.max(0, window.innerHeight - vv.height - vv.offsetTop) : 0;
    keyBar.style.setProperty('--kb-offset', kbOffset + 'px');
    const inset = keyBar.hidden ? 0 : kbOffset + (keyBar.offsetHeight || 44);
    zoom?.setKeyboardInset?.(inset, input.getAnchorClientY?.());
  }
  window.visualViewport?.addEventListener('resize', syncKeyBarPosition);
  window.visualViewport?.addEventListener('scroll', syncKeyBarPosition);

  const modButtons = new Map();
  input.onModifiersChange = () => {
    for (const [code, b] of modButtons) {
      b.setAttribute('aria-pressed', String(input.hasModifier(code)));
    }
  };

  function buildKeyBar() {
    keyBar.replaceChildren();
    modButtons.clear();
    const platform = getHost()?.platform;
    const isWin = platform === 'windows';
    const isLinux = platform === 'linux';
    const mods = isWin
      ? [
          ['ControlLeft', 'Ctrl'],
          ['MetaLeft', 'Win'],
          ['AltLeft', 'Alt'],
          ['ShiftLeft', 'Shift'],
        ]
      : isLinux
        ? [
            ['ControlLeft', 'Ctrl'],
            ['MetaLeft', 'Super'],
            ['AltLeft', 'Alt'],
            ['ShiftLeft', 'Shift'],
          ]
        : [
            ['ControlLeft', '⌃'],
            ['AltLeft', '⌥'],
            ['MetaLeft', '⌘'],
            ['ShiftLeft', '⇧'],
          ];
    const quickCombos =
      isWin || isLinux
        ? [
            ['ControlLeft', 'KeyC', '^C'],
            ['ControlLeft', 'KeyV', '^V'],
          ]
        : [
            ['MetaLeft', 'KeyC', '⌘C'],
            ['MetaLeft', 'KeyV', '⌘V'],
          ];

    const preventBlur = (btn) => {
      btn.addEventListener('pointerdown', (e) => e.preventDefault());
      btn.addEventListener('mousedown', (e) => e.preventDefault());
    };

    const addTap = (row, code, label) => {
      const b = el('button', label);
      b.type = 'button';
      preventBlur(b);
      b.onclick = () => input.keyTap(code);
      row.append(b);
    };

    const addMod = (row, code, label) => {
      const b = el('button', label);
      b.type = 'button';
      b.setAttribute('aria-pressed', String(input.hasModifier(code)));
      preventBlur(b);
      b.onclick = () => input.toggleModifier(code);
      modButtons.set(code, b);
      row.append(b);
    };

    /* Row 1: Single-tap controls & grouped solid-triangle arrow cluster (zero horizontal scrolling) */
    const topRow = el('div', null, 'keyBarRow');
    addTap(topRow, 'Escape', 'Esc');
    addTap(topRow, 'Tab', 'Tab');
    const arrowGroup = el('div', null, 'keyBarArrows');
    for (const [code, label] of [
      ['ArrowUp', '▲'],
      ['ArrowDown', '▼'],
      ['ArrowLeft', '◀'],
      ['ArrowRight', '▶'],
    ]) {
      addTap(arrowGroup, code, label);
    }
    topRow.append(arrowGroup);
    addTap(topRow, 'Delete', 'Del');

    /* Row 2: One-shot sticky modifiers (physical keyboard order) + Copy/Paste + pinned Dismiss */
    const botRow = el('div', null, 'keyBarRow');
    for (const [code, label] of mods) addMod(botRow, code, label);
    for (const [modCode, keyCode, label] of quickCombos) {
      const b = el('button', label);
      b.type = 'button';
      preventBlur(b);
      b.onclick = () => input.keyCombo(modCode, keyCode);
      botRow.append(b);
    }

    const hideBtn = el('button', '⌄', 'keyBarHide');
    hideBtn.type = 'button';
    hideBtn.setAttribute('aria-label', t('keys.hide'));
    preventBlur(hideBtn);
    hideBtn.onclick = () => {
      input.closeSoftKeyboard();
      keyBar.hidden = true;
      $('keyboardButton').setAttribute('aria-pressed', 'false');
      zoom?.setKeyboardInset?.(0);
      refreshTouchMode();
    };
    botRow.append(hideBtn);
    keyBar.append(topRow, botRow);
  }

  softKeyboard.addEventListener('focus', () => {
    if (!touchViewer) return;
    buildKeyBar();
    keyBar.hidden = false;
    mouseDock.hidden = true;
    if (dockKeyboard) dockKeyboard.hidden = true;
    $('keyboardButton').setAttribute('aria-pressed', 'true');
    syncKeyBarPosition();
    setTimeout(syncKeyBarPosition, 120);
  });
  softKeyboard.addEventListener('blur', () => {
    keyBar.hidden = true;
    $('keyboardButton').setAttribute('aria-pressed', 'false');
    zoom?.setKeyboardInset?.(0);
    refreshTouchMode();
  });

  const toggleSoftKeyboard = () => {
    closePanel();
    if (input.isSoftKeyboardOpen()) {
      input.closeSoftKeyboard();
    } else {
      input.openSoftKeyboard();
    }
  };
  $('keyboardButton').onclick = toggleSoftKeyboard;
  if (dockKeyboard) {
    dockKeyboard.onclick = (e) => {
      e.stopPropagation();
      toggleSoftKeyboard();
    };
  }

  return { refreshTouchMode };
}
