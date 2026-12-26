import { setReliableChannelCloseHandler } from './input-sender.js';
import { installTouchInput } from './input-touch.js';

export { inputSender } from './input-sender.js';

const modifierBits = {
  ShiftLeft: 1,
  ShiftRight: 1,
  ControlLeft: 2,
  ControlRight: 2,
  AltLeft: 4,
  AltRight: 4,
  MetaLeft: 8,
  MetaRight: 8,
};
const buttonBits = [1, 4, 2, 8, 16];
const clamp = (n) => Math.max(0, Math.min(1, n));

export function installInput({ stage, zoom, touchViewer, touchCursor, softKeyboard, send, cancelPending, mode, getHost, onBeforePaste, onRemoteClipboardAction }) {
  const rawTransmit = send;
  let wireButtons = 0;
  function transmit(event) {
    const ok = rawTransmit(event);
    if (event?.type === 'pointer') {
      if (ok === false) {
        if (event.action === 'down' || event.action === 'up') wireButtons = 0;
      } else if (event.action === 'down') {
        wireButtons |= buttonBits[event.button] || 0;
      } else if (event.action === 'up') {
        wireButtons &= ~(buttonBits[event.button] || 0);
      }
    }
    return ok;
  }
  let pendingInput = null;
  let inputGeneration = 0;
  let queuedMove = null;
  function enqueue(command) {
    if (!pendingInput) {
      const result = command();
      if (!result?.then) return result;
      pendingInput = result;
    } else {
      const generation = inputGeneration;
      pendingInput = pendingInput.then(() => {
        if (generation === inputGeneration) return command();
      });
    }
    const tail = pendingInput;
    tail.finally(() => { if (pendingInput === tail) pendingInput = null; });
  }
  send = (event) => {
    if (pendingInput && event.type === 'pointer' && event.action === 'move') {
      if (
        queuedMove &&
        queuedMove.event.buttons === event.buttons &&
        queuedMove.event.modifiers === event.modifiers
      ) {
        queuedMove.event = event;
      } else {
        const slot = { event };
        queuedMove = slot;
        enqueue(() => {
          if (queuedMove === slot) queuedMove = null;
          transmit(slot.event);
        });
      }
      return;
    }
    queuedMove = null;
    enqueue(() => transmit(event));
  };
  function paste(command, payloadPromise, onCancel) {
    const generation = inputGeneration;
    const prev = pendingInput;
    const ready = (async () => {
      if (prev) await prev;
      const payload = payloadPromise ? await payloadPromise : undefined;
      if (generation !== inputGeneration) return { cancelled: true };
      return payload;
    })();
    let syncPromise;
    try {
      syncPromise = Promise.resolve(onBeforePaste(ready)).catch(() => false);
    } catch {
      syncPromise = Promise.resolve(false);
    }
    enqueue(async () => {
      await ready;
      let proceed;
      try { proceed = await syncPromise; } catch { proceed = false; }
      if (generation === inputGeneration && proceed !== false) command();
      else if (generation === inputGeneration) onCancel?.();
    });
  }
  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }
  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  function extractClipboardData(dt) {
    if (!dt) return { kind: 'empty' };
    const rawFiles = Array.from(dt.files || []);
    if (!rawFiles.length && dt.items) {
      for (const item of dt.items) {
        if (item.kind === 'file') {
          const f = item.getAsFile();
          if (f) rawFiles.push(f);
        }
      }
    }
    if (rawFiles.length) {
      const ts = Date.now();
      const files = rawFiles.map((file, i) => {
        if (file.name && file.name.trim()) return file;
        const ext = mimeToExt(file.type);
        const suffix = rawFiles.length > 1 ? `-${i + 1}` : '';
        return new File([file], `clipboard-${ts}${suffix}.${ext}`, {
          type: file.type,
          lastModified: file.lastModified,
        });
      });
      return { kind: 'files', files };
    }
    const html = dt.getData('text/html');
    const text = dt.getData('text/plain');
    if (html && (hasHtmlMedia(html) || !text)) return { kind: 'html', html, text };
    if (text) return { kind: 'text', text };
    return { kind: 'empty' };
  }
  let pendingPaste = null;
  function clearPendingPaste() {
    if (!pendingPaste) return;
    const entry = pendingPaste;
    pendingPaste = null;
    clearTimeout(entry.timer);
    entry.resolve(undefined);
  }
  const state = {
    pos: { x: 0.5, y: 0.5 },
    buttons: 0,
    latched: new Set(),
  };
  let lastClick = { button: -1, count: 0 };
  const held = new Set();
  const wireHeld = new Set();
  const pendingModReleases = new Map();
  const { latched } = state;
  let onModifiersChange = null;
  function wireModMask() {
    let mask = 0;
    for (const code of wireHeld) mask |= modifierBits[code] || 0;
    return mask;
  }
  function emitKey(action, code, flags = 0, repeat = false) {
    if (!code || code === 'Unidentified') return false;
    const bit = modifierBits[code] || 0;
    const caps = flags & 16;
    if (action === 'up') {
      if (!wireHeld.has(code)) return false;
      wireHeld.delete(code);
      const outMods = wireModMask() | caps;
      const ok = transmit({ type: 'key', action: 'up', code, modifiers: outMods, repeat: false });
      if (ok === false) {
        wireHeld.clear();
        return false;
      }
      return true;
    }
    const outMods = (bit ? (wireModMask() | bit) : (wireModMask() | (flags & 0x0f))) | caps;
    const ok = transmit({ type: 'key', action: 'down', code, modifiers: outMods, repeat: Boolean(repeat) });
    if (ok === false) {
      wireHeld.clear();
      return false;
    }
    wireHeld.add(code);
    return true;
  }
  function modifiers(event) {
    let flags =
      (event?.shiftKey ? 1 : 0) |
      (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) |
      (event?.metaKey ? 8 : 0) |
      (event?.getModifierState?.('CapsLock') ? 16 : 0);
    for (const code of latched) flags |= modifierBits[code];
    return flags;
  }
  function eventModifiers(event) {
    return (
      (event?.shiftKey ? 1 : 0) |
      (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) |
      (event?.metaKey ? 8 : 0) |
      (event?.getModifierState?.('CapsLock') ? 16 : 0)
    );
  }
  function key(action, code, flags = 0, repeat = false) {
    queuedMove = null;
    enqueue(() => emitKey(action, code, flags, repeat));
  }
  function consumeLatched() {
    if (!latched.size) return [];
    const codes = [...latched];
    latched.clear();
    for (const c of codes) pendingModReleases.set(c, (pendingModReleases.get(c) || 0) + 1);
    onModifiersChange?.();
    return codes;
  }
  function releaseLatchedCodes(codes, emit) {
    const active = [];
    for (const c of codes) {
      const n = pendingModReleases.get(c) || 0;
      if (!n) continue;
      if (n === 1) pendingModReleases.delete(c);
      else pendingModReleases.set(c, n - 1);
      if (!held.has(c)) active.push(c);
    }
    for (const c of active) {
      emit('up', c, 0);
    }
  }
  function clearLatched() {
    const codes = consumeLatched();
    if (!codes.length) return;
    releaseLatchedCodes(codes, (action, code, flags) => key(action, code, flags));
  }
  function keyTap(code) {
    key('down', code, 0);
    key('up', code, 0);
    if (latched.size && !modifierBits[code]) clearLatched();
  }
  function toggleModifier(code) {
    if (!modifierBits[code]) return;
    if (latched.has(code)) {
      latched.delete(code);
      if (!held.has(code)) key('up', code, 0);
    } else {
      latched.add(code);
      key('down', code, 0);
    }
    onModifiersChange?.();
  }
  function pointAt(clientX, clientY, crop = false) {
    const frame = zoom.frame;
    if (!frame) return null;
    const { viewport } = zoom;
    if (!crop && (clientX < viewport.left || clientX >= viewport.left + viewport.width ||
                  clientY < viewport.top || clientY >= viewport.top + viewport.height)) return null;
    const x = (clientX - frame.left) / frame.width,
      y = (clientY - frame.top) / frame.height;
    if (!crop && (x < 0 || x > 1 || y < 0 || y > 1)) return null;
    return { x: clamp(x), y: clamp(y) };
  }
  function pointer(action, button, flags = 0, detail = 0) {
    if (action === 'down') {
      const now = performance.now();
      const frame = zoom.frame;
      const adjacent =
        frame &&
        Math.abs(lastClick.x - state.pos.x) * frame.width < 5 &&
        Math.abs(lastClick.y - state.pos.y) * frame.height < 5;
      const count =
        detail ||
        (lastClick.button === button && now - lastClick.at < 480 && adjacent
          ? Math.min(3, lastClick.count + 1)
          : 1);
      lastClick = { ...state.pos, button, count, at: now };
      state.buttons |= buttonBits[button];
    } else if (action === 'up') {
      state.buttons &= ~buttonBits[button];
    }
    const event = {
      type: 'pointer',
      action,
      ...state.pos,
      button,
      buttons: state.buttons,
      clickCount: detail || lastClick.count || 1,
      modifiers: flags,
    };
    send(event);
    renderCursor();
  }

  // Mouse events supply the OS multi-click count. Keep a drag active across the video edges.
  stage.addEventListener('mousedown', (event) => {
    if (event.button === 3 || event.button === 4) event.preventDefault();
    const p = pointAt(event.clientX, event.clientY);
    if (!p || !buttonBits[event.button]) return;
    event.preventDefault();
    stage.focus({ preventScroll: true });
    state.pos = p;
    pointer('down', event.button, modifiers(event), event.detail);
  });
  window.addEventListener('mousemove', (event) => {
    updateHudAvoidance(event.clientX, event.clientY);
    if (!state.buttons && !stage.contains(event.target)) return;
    const p = pointAt(event.clientX, event.clientY, Boolean(state.buttons));
    if (!p) return;
    state.pos = p;
    pointer('move', 0, modifiers(event));
  });
  document.addEventListener('mouseleave', () => clearHudAvoidance());
  window.addEventListener('mouseup', (event) => {
    const bit = buttonBits[event.button];
    if (!bit || !(state.buttons & bit)) {
      if ((event.button === 3 || event.button === 4) && (event.target === stage || stage.contains(event.target))) {
        event.preventDefault();
      }
      return;
    }
    event.preventDefault();
    state.pos = pointAt(event.clientX, event.clientY, true) || state.pos;
    pointer('up', event.button, modifiers(event), event.detail);
  });
  stage.addEventListener('auxclick', (event) => {
    if (event.button === 3 || event.button === 4) event.preventDefault();
  });
  stage.addEventListener('contextmenu', (event) => event.preventDefault());
  let pinch, pinchTimer;
  function changePinch(point, amount) {
    if (!pinch) send({ type: 'magnify', phase: 'begin', ...point, amount: 0 });
    pinch = point;
    if (amount && Number.isFinite(amount)) send({ type: 'magnify', phase: 'change', ...point, amount });
  }
  function endPinch() {
    if (pinch) send({ type: 'magnify', phase: 'end', ...pinch, amount: 0 });
    pinch = null;
    clearTimeout(pinchTimer);
  }

  // Convert cumulative gesture scale to incremental delta.
  let scale = 1;
  stage.addEventListener('gesturestart', (event) => {
    event.preventDefault();
    if (isTouchGestureActive()) return;
    const point = pointAt(event.clientX, event.clientY);
    if (!point) return;
    scale = 1;
    changePinch(point, 0);
  });
  stage.addEventListener('gesturechange', (event) => {
    event.preventDefault();
    if (isTouchGestureActive() || !pinch) return;
    changePinch(pointAt(event.clientX, event.clientY, true) || pinch, event.scale / scale - 1);
    scale = event.scale;
  });
  stage.addEventListener('gestureend', (event) => {
    event.preventDefault();
    if (!pinch) return;
    endPinch();
  });

  stage.addEventListener(
    'wheel',
    (event) => {
      if (event.defaultPrevented) return;
      if (event.ctrlKey) event.preventDefault();
      const p = pointAt(event.clientX, event.clientY);
      if (!p) return;
      event.preventDefault();
      const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? stage.clientHeight : 1;
      if (event.ctrlKey) {
        const rawExp = (-event.deltaY * unit) / 100;
        const exp = Number.isFinite(rawExp) ? Math.max(-4, Math.min(4, rawExp)) : 0;
        changePinch(p, Math.expm1(exp));
        clearTimeout(pinchTimer);
        pinchTimer = setTimeout(endPinch, 120);
        return;
      }
      send({
        type: 'wheel',
        ...p,
        dx: event.deltaX * unit,
        dy: event.deltaY * unit,
        modifiers: modifiers(event),
      });
    },
    { passive: false },
  );

  function hardwareKey(event) {
    if (!event.code || event.code === 'Unidentified') return;
    const down = event.type === 'keydown';
    if (down && getHost?.()?.platform === 'windows' &&
        event.ctrlKey && event.altKey && !event.metaKey &&
        (event.code === 'End' || event.code === 'Delete')) {
      event.preventDefault();
      if (!event.repeat) sendSas();
      return;
    }
    if (down && !event.repeat && onBeforePaste && event.code === 'KeyV' &&
        ((event.metaKey && !event.shiftKey) || event.ctrlKey) && !event.altKey) {
      const mods = eventModifiers(event);
      held.add(event.code);
      clearPendingPaste();
      let resolvePaste;
      const payloadPromise = new Promise((resolve) => { resolvePaste = resolve; });
      const entry = {
        resolve(payload) {
          if (pendingPaste === entry) pendingPaste = null;
          clearTimeout(entry.timer);
          resolvePaste(payload);
        },
        timer: setTimeout(() => entry.resolve(undefined), 80),
      };
      pendingPaste = entry;
      paste(
        () => emitKey('down', 'KeyV', mods, false),
        payloadPromise,
        () => { held.delete('KeyV'); },
      );
      return;
    }
    if (down && !event.repeat && onRemoteClipboardAction &&
        (event.code === 'KeyC' || event.code === 'KeyX') &&
        ((event.metaKey && !event.shiftKey) || event.ctrlKey) && !event.altKey) {
      enqueue(() => onRemoteClipboardAction());
    }
    event.preventDefault();
    if (down) {
      held.add(event.code);
    } else {
      held.delete(event.code);
      if (latched.delete(event.code)) onModifiersChange?.();
    }
    key(down ? 'down' : 'up', event.code, eventModifiers(event), event.repeat);
  }
  stage.addEventListener('keydown', hardwareKey);
  stage.addEventListener('keyup', hardwareKey);
  window.addEventListener('paste', (event) => {
    if (!onBeforePaste || !pendingPaste) return;
    if (document.activeElement !== stage && !stage.contains(document.activeElement)) return;
    event.preventDefault();
    pendingPaste.resolve(extractClipboardData(event.clipboardData));
  });

  const {
    renderCursor,
    updateHudAvoidance,
    clearHudAvoidance,
    moveTrackpad,
    cancelGesture,
    cancelSoftKeyboard,
    isTouchGestureActive,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
  } = installTouchInput({
    stage,
    zoom,
    touchViewer,
    touchCursor,
    softKeyboard,
    mode,
    state,
    modifiers,
    pointAt,
    pointer,
    send,
    transmit,
    emitKey,
    enqueue,
    paste,
    keyTap,
    clearLatched,
    consumeLatched,
    releaseLatchedCodes,
    onBeforePaste,
    onRemoteClipboardAction,
  });

  function releaseAll() {
    cancelPending?.();
    rawTransmit.cancelPending?.();
    cancelSoftKeyboard();
    inputGeneration++;
    clearPendingPaste();
    pendingInput = null;
    queuedMove = null;
    endPinch();
    const hadLatched = latched.size > 0;
    for (const code of [...wireHeld]) emitKey('up', code, 0);
    held.clear();
    wireHeld.clear();
    latched.clear();
    pendingModReleases.clear();
    if (hadLatched) onModifiersChange?.();
    const buttonsToRelease = wireButtons | state.buttons;
    for (let button = 0; button < buttonBits.length; button++)
      if (buttonsToRelease & buttonBits[button]) pointer('up', button);
    state.buttons = 0;
    wireButtons = 0;
    cancelGesture();
  }
  function sendSas() {
    releaseAll();
    return transmit({ type: 'sas' });
  }
  function resetOnChannelClose() {
    cancelPending?.();
    rawTransmit.cancelPending?.();
    cancelSoftKeyboard();
    inputGeneration++;
    clearPendingPaste();
    pendingInput = null;
    queuedMove = null;
    endPinch();
    const hadLatched = latched.size > 0;
    held.clear();
    wireHeld.clear();
    latched.clear();
    pendingModReleases.clear();
    if (hadLatched) onModifiersChange?.();
    state.buttons = 0;
    wireButtons = 0;
    cancelGesture();
  }
  setReliableChannelCloseHandler(resetOnChannelClose);
  // Release device state on deactivation.
  window.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  stage.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) releaseAll({ cancelPaste: true });
  });
  return {
    releaseAll,
    sendSas,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
    getAnchorClientY() {
      const { frame } = zoom;
      return frame ? frame.top + state.pos.y * frame.height : null;
    },
    keyTap,
    keyCombo(modCode, keyCode) {
      const bit = modifierBits[modCode] || 0;
      const consumed = consumeLatched();
      const combo = () => {
        const pressed = !wireHeld.has(modCode);
        if (pressed) emitKey('down', modCode, 0);
        emitKey('down', keyCode, 0);
        emitKey('up', keyCode, 0);
        if (pressed) emitKey('up', modCode, 0);
        if (consumed.length) releaseLatchedCodes(consumed, emitKey);
      };
      if (onBeforePaste && keyCode === 'KeyV' && (bit === 2 || bit === 8)) {
        paste(combo, undefined, () => {
          if (consumed.length) releaseLatchedCodes(consumed, emitKey);
        });
      }
      else if (onRemoteClipboardAction && (keyCode === 'KeyC' || keyCode === 'KeyX') && (bit === 2 || bit === 8)) {
        enqueue(() => {
          onRemoteClipboardAction();
          combo();
        });
      } else enqueue(combo);
    },
    toggleModifier,
    clearLatched,
    hasModifier: (code) => latched.has(code),
    set onModifiersChange(fn) {
      onModifiersChange = fn;
    },
    showCursor() {
      if (zoom.frame) {
        moveTrackpad(0, 0);
        pointer('move', 0, modifiers());
      } else {
        renderCursor();
      }
    },
    syncCursor() {
      renderCursor();
    },
    mouseButtonDown(button) {
      if (!zoom.frame || !buttonBits[button]) return;
      moveTrackpad(0, 0);
      if (!(state.buttons & buttonBits[button])) pointer('down', button, modifiers());
    },
    mouseButtonUp(button) {
      if (state.buttons & buttonBits[button]) pointer('up', button, modifiers());
    },
    dragTrackpad(dx, dy) {
      if (!zoom.frame) return;
      moveTrackpad(dx, dy);
      pointer('move', 0, modifiers());
    },
    scroll(dx, dy) {
      if (!zoom.frame) return;
      send({ type: 'wheel', ...state.pos, dx, dy, modifiers: modifiers() });
    },
  };
}
