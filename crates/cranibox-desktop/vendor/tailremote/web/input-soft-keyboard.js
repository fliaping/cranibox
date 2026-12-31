export const modifierBits = {
  ShiftLeft: 1,
  ShiftRight: 1,
  ControlLeft: 2,
  ControlRight: 2,
  AltLeft: 4,
  AltRight: 4,
  MetaLeft: 8,
  MetaRight: 8,
};
export const swapCodes = {
  ControlLeft: 'MetaLeft',
  ControlRight: 'MetaRight',
  MetaLeft: 'ControlLeft',
  MetaRight: 'ControlRight',
};
export const isMetaCode = (code) => code === 'MetaLeft' || code === 'MetaRight';
export const swapModBits = (flags) => (flags & ~10) | ((flags & 2) << 2) | ((flags & 8) >> 2);

export function canSwapCtrlCmd(hostPlatform, touchViewer = false) {
  if (touchViewer || !hostPlatform) return false;
  const ua = typeof navigator !== 'undefined' ? (navigator.userAgent || '') : '';
  const plat = typeof navigator !== 'undefined' ? (navigator.platform || ua) : '';
  if (/iPhone|iPad|iPod|Android/i.test(ua)) return false;
  return /Mac/i.test(plat) ? (hostPlatform === 'windows' || hostPlatform === 'linux') : hostPlatform === 'macos';
}

export function isClipboardShortcut(code, mods) {
  if (!((((mods & 8) && !(mods & 1)) || (mods & 2)) && !(mods & 4))) return null;
  if (code === 'KeyV') return 'paste';
  if (code === 'KeyC' || code === 'KeyX') return 'copy';
  return null;
}

const softUnshiftedCodes = {
  ' ': 'Space',
  '-': 'Minus',
  '=': 'Equal',
  '[': 'BracketLeft',
  ']': 'BracketRight',
  '\\': 'Backslash',
  ';': 'Semicolon',
  "'": 'Quote',
  '`': 'Backquote',
  ',': 'Comma',
  '.': 'Period',
  '/': 'Slash',
};

const softShiftedCodes = {
  '!': 'Digit1',
  '@': 'Digit2',
  '#': 'Digit3',
  '$': 'Digit4',
  '%': 'Digit5',
  '^': 'Digit6',
  '&': 'Digit7',
  '*': 'Digit8',
  '(': 'Digit9',
  ')': 'Digit0',
  '_': 'Minus',
  '+': 'Equal',
  '{': 'BracketLeft',
  '}': 'BracketRight',
  '|': 'Backslash',
  ':': 'Semicolon',
  '"': 'Quote',
  '\u201c': 'Quote',
  '\u201d': 'Quote',
  '~': 'Backquote',
  '<': 'Comma',
  '>': 'Period',
  '?': 'Slash',
};

export function resolveSoftShortcut(value, mods) {
  if (typeof value !== 'string' || value.length !== 1 || !mods) return null;
  if (/^[a-z]$/i.test(value)) return { code: 'Key' + value.toUpperCase(), shift: false };
  if (/^\d$/.test(value)) return { code: 'Digit' + value, shift: false };
  const unshifted = softUnshiftedCodes[value];
  if (unshifted) return { code: unshifted, shift: false };
  if (mods & 14) {
    if (value === '\u2018' || value === '\u2019') return { code: 'Quote', shift: false };
    const shifted = softShiftedCodes[value];
    if (shifted) return { code: shifted, shift: true };
  }
  return null;
}

const hangulDegradedKeys = new Set(['', 'HangulMode', 'Process', 'Unidentified', 'Alt', 'AltGraph']);
const hangulDegradedKeyCodes = new Set([21, 18, 229]);
export function isZenkakuHankaku(key) {
  return key === 'Hankaku' || key === 'Zenkaku' || key === 'ZenkakuHankaku';
}

const imeKeyCodes = new Map([
  ['HangulMode', 'Lang1'],
  ['HanjaMode', 'Lang2'],
  ['KanaMode', 'KanaMode'],
  ['Hiragana', 'KanaMode'],
  ['Katakana', 'KanaMode'],
  ['HiraganaKatakana', 'KanaMode'],
  ['Convert', 'Convert'],
  ['NonConvert', 'NonConvert'],
  ['Eisu', 'Lang2'],
  ['Alphanumeric', 'Lang2'],
]);

export function isAndroidTouchDevice(touchViewer) {
  return Boolean(
    touchViewer &&
    typeof navigator !== 'undefined' &&
    /Android/i.test(navigator.userAgent || ''),
  );
}

const androidControlKeyCodes = new Map([
  ['Backspace', 'Backspace'],
  ['Enter', 'Enter'],
  ['Tab', 'Tab'],
  ['Escape', 'Escape'],
  ['Delete', 'Delete'],
  ['ArrowUp', 'ArrowUp'],
  ['ArrowDown', 'ArrowDown'],
  ['ArrowLeft', 'ArrowLeft'],
  ['ArrowRight', 'ArrowRight'],
  ['Home', 'Home'],
  ['End', 'End'],
  ['PageUp', 'PageUp'],
  ['PageDown', 'PageDown'],
  ['Insert', 'Insert'],
]);

function androidCharToCode(key) {
  if (/^[a-z]$/i.test(key)) return 'Key' + key.toUpperCase();
  if (/^\d$/.test(key)) return 'Digit' + key;
  return softUnshiftedCodes[key] || softShiftedCodes[key] || '';
}

function resolveAndroidFallbackCode(event) {
  const key = event.key || '';
  if (!key) return '';
  if (key === 'Control' || key === 'Alt' || key === 'Meta') {
    return key + (event.location === 2 ? 'Right' : 'Left');
  }
  const ctrl = androidControlKeyCodes.get(key);
  if (ctrl) return ctrl;
  if (/^F([1-9]|1[0-2])$/.test(key)) return key;
  if (event.ctrlKey || event.altKey || event.metaKey) {
    return androidCharToCode(key);
  }
  return '';
}

export function createKeyCodeResolver(held, { androidFallback = false, getHostPlatform } = {}) {
  const resolvedCodes = new Map();
  const unresolvedShifts = new Map();
  const androidFallbackHeld = new Map();

  function androidFallbackKey(event) {
    const key = event.key || '';
    if (key === 'Control' || key === 'Shift' || key === 'Alt' || key === 'Meta') {
      return 'm:' + key + ':' + (event.location || 0);
    }
    const phys = androidCharToCode(key);
    if (phys) return 'p:' + phys;
    if (event.keyCode && event.keyCode !== 229) return 'c:' + event.keyCode;
    return key ? 'k:' + key.toLowerCase() : '';
  }

  function rawKeyCode(event) {
    return event.code && event.code !== 'Unidentified' ? event.code : '';
  }

  function isUnresolvedShift(raw, event) {
    return !raw && event.key === 'Shift';
  }

  function resolveStaticCode(raw, event) {
    if (event.key === 'HangulMode') {
      return getHostPlatform?.() === 'macos' ? 'HangulMode' : 'Lang1';
    }
    if ((!raw || raw === 'Lang5' || raw === 'ZenkakuHankaku') && isZenkakuHankaku(event.key)) return 'Backquote';
    if (raw) return raw;
    const ime = imeKeyCodes.get(event.key);
    if (ime) return ime;
    return androidFallback ? resolveAndroidFallbackCode(event) : '';
  }

  function matchesResolvedEntry(raw, event, entry) {
    if (!entry) return false;
    if (raw) return true;
    if (entry.code === 'Backquote' && isZenkakuHankaku(event.key)) return true;
    if (!hangulDegradedKeys.has(event.key || '')) return false;
    const kc = event.keyCode || 0;
    if (kc && kc !== entry.keyCode && !hangulDegradedKeyCodes.has(kc)) return false;
    if (event.location && entry.location && event.location !== entry.location) return false;
    return true;
  }

  function findShiftByLocation(loc) {
    let found = '';
    for (const [code, entryLoc] of unresolvedShifts) {
      if (entryLoc === loc) found = code;
    }
    return found;
  }

  function lastUnresolvedShift() {
    let found = '';
    for (const code of unresolvedShifts.keys()) found = code;
    return found;
  }

  function resolveUnresolvedShiftDown(event) {
    const loc = event.location || 0;
    if (event.repeat) {
      if (loc === 2 && (unresolvedShifts.has('ShiftRight') || held.has('ShiftRight'))) return 'ShiftRight';
      if (loc === 1 && (unresolvedShifts.has('ShiftLeft') || held.has('ShiftLeft'))) return 'ShiftLeft';
      if (unresolvedShifts.size === 1) return lastUnresolvedShift();
      const byLoc = findShiftByLocation(loc);
      if (byLoc) return byLoc;
      const hasL = held.has('ShiftLeft');
      const hasR = held.has('ShiftRight');
      if (hasL !== hasR) return hasR ? 'ShiftRight' : 'ShiftLeft';
    }
    if (loc === 2 || loc === 1) {
      const code = loc === 2 ? 'ShiftRight' : 'ShiftLeft';
      const migrated = migrateInferredShift(code, loc);
      if (migrated) return migrated;
      unresolvedShifts.set(code, loc);
      return code;
    }
    const code = held.has('ShiftLeft') && !held.has('ShiftRight') ? 'ShiftRight' : 'ShiftLeft';
    unresolvedShifts.set(code, loc);
    return code;
  }

  function migrateInferredShift(code, newLoc) {
    if ((code === 'ShiftLeft' || code === 'ShiftRight') && unresolvedShifts.get(code) === 0) {
      const other = code === 'ShiftLeft' ? 'ShiftRight' : 'ShiftLeft';
      if (!held.has(other)) {
        unresolvedShifts.delete(code);
        if (newLoc) unresolvedShifts.set(code, newLoc);
        unresolvedShifts.set(other, 0);
        return other;
      }
    }
    return '';
  }

  function matchHeldShiftFallback(code) {
    if ((code === 'ShiftLeft' || code === 'ShiftRight') && !held.has(code) && !unresolvedShifts.has(code)) {
      const other = code === 'ShiftLeft' ? 'ShiftRight' : 'ShiftLeft';
      if (unresolvedShifts.get(other) === 0 || held.has(other)) return other;
    }
    return '';
  }

  function resolveUnresolvedShiftUp(event) {
    const loc = event.location || 0;
    if (loc === 2) {
      if (unresolvedShifts.delete('ShiftRight') || held.has('ShiftRight')) return 'ShiftRight';
      if (unresolvedShifts.get('ShiftLeft') === 0 || held.has('ShiftLeft')) {
        unresolvedShifts.delete('ShiftLeft');
        return 'ShiftLeft';
      }
      return 'ShiftRight';
    }
    if (loc === 1) {
      if (unresolvedShifts.delete('ShiftLeft') || held.has('ShiftLeft')) return 'ShiftLeft';
      if (unresolvedShifts.get('ShiftRight') === 0 || held.has('ShiftRight')) {
        unresolvedShifts.delete('ShiftRight');
        return 'ShiftRight';
      }
      return 'ShiftLeft';
    }
    const code = findShiftByLocation(loc) || lastUnresolvedShift() ||
      (held.has('ShiftRight') && !held.has('ShiftLeft') ? 'ShiftRight' : 'ShiftLeft');
    unresolvedShifts.delete(code);
    const other = code === 'ShiftLeft' ? 'ShiftRight' : 'ShiftLeft';
    if (held.has(other)) unresolvedShifts.set(other, 0);
    return code;
  }

  function hasResolvedKey(event) {
    const raw = rawKeyCode(event);
    if (isUnresolvedShift(raw, event)) return true;
    if (resolveStaticCode(raw, event)) return true;
    if (androidFallback && !raw && event.type === 'keyup' && androidFallbackHeld.has(androidFallbackKey(event))) {
      return true;
    }
    if (event.type !== 'keyup' && !event.repeat) return false;
    return matchesResolvedEntry(raw, event, resolvedCodes.get(raw));
  }

  function resolveEvent(event, onStaleRelease) {
    const down = event.type === 'keydown';
    const raw = rawKeyCode(event);
    if (isUnresolvedShift(raw, event)) {
      return down ? resolveUnresolvedShiftDown(event) : resolveUnresolvedShiftUp(event);
    }
    if (down) {
      const entry = resolvedCodes.get(raw);
      const prev = matchesResolvedEntry(raw, event, entry) ? entry.code : undefined;
      const code = event.repeat && prev ? prev : resolveStaticCode(raw, event);
      if (!code) return '';
      if (androidFallback && !raw) {
        const fbKey = androidFallbackKey(event);
        if (fbKey) androidFallbackHeld.set(fbKey, code);
      }
      if (event.repeat) {
        const fallback = matchHeldShiftFallback(code);
        if (fallback) return fallback;
      } else {
        const migrated = migrateInferredShift(code, 0);
        if (migrated) return migrated;
      }
      if (prev && prev !== code) {
        resolvedCodes.delete(raw);
        onStaleRelease?.(prev);
      }
      if (code !== raw && !(event.repeat && prev)) {
        resolvedCodes.set(raw, { code, keyCode: event.keyCode || 0, location: event.location || 0 });
      }
      return code;
    }
    const entry = resolvedCodes.get(raw);
    let code;
    if (androidFallback && !raw) {
      const fbKey = androidFallbackKey(event);
      if (fbKey && androidFallbackHeld.has(fbKey)) {
        code = androidFallbackHeld.get(fbKey);
        androidFallbackHeld.delete(fbKey);
      }
    }
    if (!code) code = matchesResolvedEntry(raw, event, entry) ? entry.code : resolveStaticCode(raw, event);
    if (code) {
      if (resolvedCodes.size) {
        for (const [source, resolved] of resolvedCodes) {
          if (resolved.code === code) resolvedCodes.delete(source);
        }
      }
      const fallback = matchHeldShiftFallback(code);
      if (fallback) {
        unresolvedShifts.delete(fallback);
        return fallback;
      }
      unresolvedShifts.delete(code);
    }
    return code;
  }

  function clear() {
    resolvedCodes.clear();
    unresolvedShifts.clear();
    androidFallbackHeld.clear();
  }

  return { hasResolvedKey, resolveEvent, clear };
}

export function installSoftKeyboard({
  stage,
  touchViewer,
  softKeyboard,
  latched,
  modifiers,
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
  onHardwareKey,
  onProxyBlur,
  isCapturingPaste,
}) {
  const spacer = '\u200b';
  const androidProxy = isAndroidTouchDevice(touchViewer);
  let compositionTimer = 0;
  let compositionCancelled = false;
  let composing = false;
  let committed = '';
  let fieldLength = spacer.length;
  let softKbOpen = false;
  let switchingMode = false;
  let proxyRefocusTimer = 0;
  let onOpenChange = null;

  function setInputMode(val) {
    if (!softKeyboard) return;
    softKeyboard.inputMode = val;
    softKeyboard.setAttribute?.('inputmode', val);
  }

  function resetField() {
    committed = '';
    fieldLength = spacer.length;
    if (softKeyboard.value !== spacer) {
      softKeyboard.value = spacer;
    }
    if (
      typeof softKeyboard.setSelectionRange === 'function' &&
      (softKeyboard.selectionStart !== 1 || softKeyboard.selectionEnd !== 1)
    ) {
      softKeyboard.setSelectionRange(1, 1);
    }
  }

  function clearCompositionTimer() {
    if (compositionTimer) {
      clearTimeout(compositionTimer);
      compositionTimer = 0;
    }
  }

  const graphemeSegmenter =
    typeof Intl !== 'undefined' && typeof Intl.Segmenter === 'function'
      ? new Intl.Segmenter(undefined, { granularity: 'grapheme' })
      : null;

  function fieldText() {
    return softKeyboard.value.replaceAll(spacer, '');
  }

  function diffText(prev, next) {
    if (prev === next) return { deletes: 0, added: '' };
    if (graphemeSegmenter) {
      const prevIt = graphemeSegmenter.segment(prev)[Symbol.iterator]();
      const nextIt = graphemeSegmenter.segment(next)[Symbol.iterator]();
      let p = prevIt.next();
      let n = nextIt.next();
      while (!p.done && !n.done && p.value.segment === n.value.segment) {
        p = prevIt.next();
        n = nextIt.next();
      }
      let deletes = 0;
      while (!p.done) {
        deletes++;
        p = prevIt.next();
      }
      return { deletes, added: n.done ? '' : next.slice(n.value.index) };
    }
    const prevIt = prev[Symbol.iterator]();
    const nextIt = next[Symbol.iterator]();
    let p = prevIt.next();
    let n = nextIt.next();
    let nextOffset = 0;
    while (!p.done && !n.done && p.value === n.value) {
      nextOffset += n.value.length;
      p = prevIt.next();
      n = nextIt.next();
    }
    let deletes = 0;
    while (!p.done) {
      deletes++;
      p = prevIt.next();
    }
    return { deletes, added: n.done ? '' : next.slice(nextOffset) };
  }

  function sendTextChunks(text) {
    let chunk = '';
    for (const character of text) {
      if (chunk.length + character.length > 1024) {
        send({ type: 'text', text: chunk });
        chunk = '';
      }
      chunk += character;
    }
    if (chunk) send({ type: 'text', text: chunk });
  }

  function focusProxy() {
    if (!androidProxy || !softKeyboard || softKbOpen || isCapturingPaste?.()) return false;
    const panelEl = document.getElementById?.('panel');
    const connEl = document.getElementById?.('connection');
    if (panelEl?.open || (connEl && !connEl.hidden)) return false;
    if (proxyRefocusTimer) {
      clearTimeout(proxyRefocusTimer);
      proxyRefocusTimer = 0;
    }
    setInputMode('none');
    if (document.activeElement !== softKeyboard) {
      resetField();
      softKeyboard.focus({ preventScroll: true });
    }
    return true;
  }

  function cancelSoftKeyboard() {
    compositionCancelled = true;
    composing = false;
    clearCompositionTimer();
    if (softKeyboard) resetField();
  }

  if (androidProxy && softKeyboard) {
    setInputMode('none');
    resetField();
    stage.addEventListener('focus', () => {
      if (!softKbOpen && !isCapturingPaste?.()) focusProxy();
    });
  }

  function emitSoftShortcut(shortcut, mods) {
    const { code, shift } = shortcut;
    const clipAction = isClipboardShortcut(code, mods);
    if (clipAction === 'paste' && onBeforePaste) {
      const consumed = consumeLatched ? consumeLatched() : [];
      const emit = emitKey || ((action, kcode, flags) => transmit({ type: 'key', action, code: kcode, modifiers: flags, repeat: false }));
      paste(
        () => {
          emit('down', code, mods);
          emit('up', code, mods);
          if (consumed.length) releaseLatchedCodes?.(consumed, emit);
        },
        undefined,
        () => {
          if (consumed.length) releaseLatchedCodes?.(consumed, emit);
        },
      );
      return;
    }
    if (clipAction === 'copy' && onRemoteClipboardAction) {
      enqueue(() => onRemoteClipboardAction());
    }
    keyTap(code, shift);
  }

  function flushText({ reset = false, inputType } = {}) {
    clearCompositionTimer();
    const current = fieldText();
    if (inputType === 'deleteContentBackward' && current === committed && softKeyboard.value.length < fieldLength) {
      keyTap('Backspace');
      resetField();
      return;
    }
    fieldLength = softKeyboard.value.length;
    const { deletes, added } = diffText(committed, current);
    if (deletes || added) {
      const mods = latched.size ? modifiers() : 0;
      const shortcut = !deletes && mods ? resolveSoftShortcut(added, mods) : null;
      if (shortcut) {
        emitSoftShortcut(shortcut, mods);
        resetField();
        return;
      }
      for (let i = 0; i < deletes; i++) keyTap('Backspace');
      if (added) {
        const lineBreak = inputType === 'insertLineBreak' || inputType === 'insertParagraph';
        const isSingleReturn = added === '\n' || added === '\r' || added === '\r\n';
        if (isSingleReturn) {
          keyTap('Enter');
          reset = true;
        } else if (lineBreak && (added.endsWith('\n') || added.endsWith('\r'))) {
          const prefix = added.replace(/\r?\n$|\r$/, '');
          if (prefix) sendTextChunks(prefix);
          keyTap('Enter');
          reset = true;
        } else {
          sendTextChunks(added);
        }
        if (latched.size) clearLatched?.();
      }
      committed = current;
    }
    if (
      reset ||
      (!committed && softKeyboard.value !== spacer) ||
      (!composing && committed.length > 256 && /\s$/.test(committed))
    ) {
      resetField();
    }
  }

  function finishSoftKeyboard() {
    if (!composing && compositionTimer && !compositionCancelled) flushText({ reset: true });
    cancelSoftKeyboard();
  }

  function resetSoftKeyboardBuffer({ flushComposition = false } = {}) {
    if (!softKeyboard || document.activeElement !== softKeyboard) return;
    if (composing) {
      if (flushComposition) {
        compositionCancelled = true;
        composing = false;
        flushText({ reset: false });
      }
      cancelSoftKeyboard();
      return;
    }
    if (compositionTimer) flushText({ reset: true });
    else if (committed || softKeyboard.value !== spacer) resetField();
  }

  softKeyboard.addEventListener('beforeinput', (event) => {
    if (event.isComposing) return;
    const special = {
      deleteContentBackward: 'Backspace',
      deleteContentForward: 'Delete',
      insertLineBreak: 'Enter',
      insertParagraph: 'Enter',
    }[event.inputType];
    if (!special) return;
    if (compositionTimer) flushText();
    if (special === 'Backspace' && committed && !latched.size) {
      const len = softKeyboard.value.length;
      const atEnd =
        typeof softKeyboard.selectionStart === 'number' &&
        softKeyboard.selectionStart === len &&
        softKeyboard.selectionEnd === len;
      if (atEnd && len && !softKeyboard.value.endsWith(spacer)) return;
    }
    if (event.cancelable) {
      event.preventDefault();
      if (special === 'Enter') {
        flushText({ reset: true });
      } else if (committed) {
        resetField();
      }
      keyTap(special);
    }
  });
  softKeyboard.addEventListener('focus', () => {
    compositionCancelled = false;
  });
  softKeyboard.addEventListener('compositionstart', () => {
    if (compositionTimer) flushText();
    composing = true;
    compositionCancelled = false;
  });
  softKeyboard.addEventListener('input', (event) => {
    if (event.isComposing) {
      if (compositionCancelled) {
        resetField();
        return;
      }
      const mods = latched.size ? modifiers() : 0;
      if (mods & 14) {
        const { deletes, added } = diffText(committed, fieldText());
        const shortcut = !deletes ? resolveSoftShortcut(added, mods) : null;
        if (shortcut) {
          emitSoftShortcut(shortcut, mods);
          cancelSoftKeyboard();
        }
      }
      return;
    }
    if (compositionCancelled) {
      if (event.inputType === 'insertFromComposition' || event.inputType === 'insertCompositionText') {
        resetField();
        return;
      }
      compositionCancelled = false;
    }
    flushText({ inputType: event.inputType });
  });
  softKeyboard.addEventListener('compositionend', () => {
    composing = false;
    if (compositionCancelled) {
      resetField();
      return;
    }
    clearCompositionTimer();
    compositionTimer = setTimeout(() => {
      compositionTimer = 0;
      if (composing) return;
      if (compositionCancelled) resetField();
      else flushText();
    }, 0);
  });
  softKeyboard.addEventListener('blur', (event) => {
    if (switchingMode) return;
    finishSoftKeyboard();
    if (androidProxy) {
      if (softKbOpen) {
        softKbOpen = false;
        setInputMode('none');
        onOpenChange?.(false);
      }
      const target = event?.relatedTarget || document.activeElement;
      if (target !== stage && !stage.contains?.(target) && !isCapturingPaste?.()) {
        onProxyBlur?.(event);
      }
    }
  });
  if (androidProxy && onHardwareKey) {
    const onProxyKey = (event) => {
      const isModKey =
        event.key === 'Shift' || event.key === 'Control' || event.key === 'Alt' || event.key === 'Meta';
      const isShortcutModKey = event.key === 'Control' || event.key === 'Alt' || event.key === 'Meta';
      if (event.type === 'keydown') {
        if (isShortcutModKey) {
          resetSoftKeyboardBuffer();
        } else if (!isModKey) {
          const hasShortcutMod = Boolean(event.ctrlKey || event.altKey || event.metaKey);
          if (
            !hasShortcutMod &&
            (event.isComposing ||
              composing ||
              event.keyCode === 229 ||
              event.key === 'Process' ||
              event.key === 'Unidentified')
          ) {
            return;
          }
          if (composing) cancelSoftKeyboard();
          else if (compositionTimer) flushText();
        }
      }
      onHardwareKey(event);
      if (event.type === 'keydown' && !isModKey && event.defaultPrevented) {
        if (composing) cancelSoftKeyboard();
        else if (committed || softKeyboard.value !== spacer) resetField();
        if (!event.repeat && latched.size) clearLatched?.();
      }
    };
    softKeyboard.addEventListener('keydown', onProxyKey);
    softKeyboard.addEventListener('keyup', onProxyKey);
  }

  return {
    cancelSoftKeyboard,
    resetSoftKeyboardBuffer,
    openSoftKeyboard() {
      compositionCancelled = false;
      if (androidProxy) {
        if (proxyRefocusTimer) {
          clearTimeout(proxyRefocusTimer);
          proxyRefocusTimer = 0;
        }
        softKbOpen = true;
        setInputMode('text');
        resetField();
        if (document.activeElement === softKeyboard) {
          switchingMode = true;
          softKeyboard.blur?.();
          softKeyboard.focus({ preventScroll: true });
          switchingMode = false;
        } else {
          softKeyboard.focus({ preventScroll: true });
        }
        onOpenChange?.(true);
        return;
      }
      resetField();
      softKeyboard.focus({ preventScroll: true });
    },
    closeSoftKeyboard() {
      if (androidProxy) {
        const wasOpen = softKbOpen;
        softKbOpen = false;
        setInputMode('none');
        finishSoftKeyboard();
        if (document.activeElement === softKeyboard) {
          switchingMode = true;
          softKeyboard.blur?.();
          switchingMode = false;
          if (proxyRefocusTimer) clearTimeout(proxyRefocusTimer);
          proxyRefocusTimer = setTimeout(() => {
            proxyRefocusTimer = 0;
            focusProxy();
          }, 0);
        }
        if (wasOpen) onOpenChange?.(false);
        return;
      }
      if (document.activeElement === softKeyboard) {
        softKeyboard.blur?.();
        stage.focus({ preventScroll: true });
      }
    },
    isSoftKeyboardOpen: () => (androidProxy ? softKbOpen : document.activeElement === softKeyboard),
    focusInputProxy: focusProxy,
    isAndroidProxy: () => androidProxy,
    setOnSoftKeyboardStateChange(fn) {
      onOpenChange = fn;
    },
  };
}
