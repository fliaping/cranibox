import { api } from './api.js';
import { localizeError, localizeUnexpectedResponse, t } from './i18n.js';
import { formatBytes, uploadPastedFiles } from './transfer-queue.js';

export function installClipboard({ getCurrent, getHostName, showTransferToast, hideTransferToast }) {
  let lastLocalSig = null;
  let remoteOwnsClipboard = false;
  let leftSinceRemoteOwnership = false;
  let remoteClipboardVersion = 0;
  let localSnapshot = Promise.resolve();
  let clipboardGetInFlight = null;
  let clipboardGetDirty = false;
  let clipboardGetAbort = null;
  let clipboardPostChain = Promise.resolve();
  let clipboardPostInFlight = 0;
  let clipboardPostSessionKey = null;
  let inFlightPostSig = null;
  let inFlightPostEchoConsumed = false;
  const pendingEchoes = [];
  let pendingRemoteAfterPost = false;
  let pendingRemoteAfterPostSessionKey = null;
  let pendingRemoteAfterPostVersion = 0;
  let clipboardWriteInFlight = null;
  let clipboardWriteTimer = null;
  let pendingClipboardWrite = null;
  let lastSessionKey = null;

  function isPostInFlightFor(sessKey) {
    return clipboardPostInFlight > 0 && clipboardPostSessionKey === sessKey;
  }

  function prunePendingEchoes(now = performance.now()) {
    for (let i = pendingEchoes.length - 1; i >= 0; i--) {
      if (pendingEchoes[i].expiresAt <= now) pendingEchoes.splice(i, 1);
    }
  }

  function clearPendingEchoes() {
    pendingEchoes.length = 0;
  }

  function expectPostEcho(sig) {
    if (!sig) return;
    const now = performance.now();
    prunePendingEchoes(now);
    pendingEchoes.push({ sig, expiresAt: now + 500 });
    if (pendingEchoes.length > 16) pendingEchoes.shift();
  }

  function consumeExpectedEcho(sig, sessKey) {
    if (isPostInFlightFor(sessKey) && !inFlightPostEchoConsumed && sig === inFlightPostSig) {
      inFlightPostEchoConsumed = true;
      return true;
    }
    const now = performance.now();
    prunePendingEchoes(now);
    const idx = pendingEchoes.findIndex((entry) => entry.sig === sig);
    if (idx !== -1) {
      pendingEchoes.splice(idx, 1);
      return true;
    }
    return false;
  }

  function cancelPendingClipboardWrite() {
    if (clipboardWriteTimer) {
      clearTimeout(clipboardWriteTimer);
      clipboardWriteTimer = null;
    }
    pendingClipboardWrite = null;
  }

  function drainClipboardWrites() {
    if (clipboardWriteInFlight) return clipboardWriteInFlight;
    const run = (async () => {
      while (pendingClipboardWrite && !clipboardWriteTimer) {
        const next = pendingClipboardWrite;
        pendingClipboardWrite = null;
        await applyRemoteClipboardText(next.text, next.version, next.sessKey);
      }
    })();
    clipboardWriteInFlight = run;
    run.finally(() => {
      if (clipboardWriteInFlight === run) {
        clipboardWriteInFlight = null;
        if (pendingClipboardWrite && !clipboardWriteTimer) {
          void drainClipboardWrites();
        }
      }
    });
    return run;
  }

  async function flushPendingClipboardWrite(sessKey) {
    if (clipboardWriteTimer) {
      clearTimeout(clipboardWriteTimer);
      clipboardWriteTimer = null;
    }
    if (
      pendingClipboardWrite &&
      (pendingClipboardWrite.sessKey !== sessKey || pendingClipboardWrite.version !== remoteClipboardVersion)
    ) {
      pendingClipboardWrite = null;
    }
    if (clipboardWriteInFlight || pendingClipboardWrite) {
      await drainClipboardWrites();
    }
  }

  function sessionKey(sess) {
    if (!sess) return null;
    return sess.id !== undefined ? sess.id : sess;
  }

  function activeSessionKey() {
    const key = sessionKey(typeof getCurrent === 'function' ? getCurrent() : null);
    if (key !== lastSessionKey) {
      lastSessionKey = key;
      remoteClipboardVersion++;
      remoteOwnsClipboard = false;
      leftSinceRemoteOwnership = false;
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      inFlightPostEchoConsumed = false;
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
    }
    return key;
  }

  window.addEventListener('blur', () => {
    if (remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });
  document.addEventListener('visibilitychange', () => {
    if (document.hidden && remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });

  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  const textSig = (text) => `text:${text.length}:${text}`;
  const htmlSig = (html, text) => `html:${html.length}:${html}|${text.length}:${text}`;
  const filesSig = (files) => 'files:' + files.map((f) => `${f.name}:${f.size}:${f.lastModified}`).join('|');

  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }

  async function imageSig(blob, type) {
    const head = new Uint8Array(await blob.slice(0, 64).arrayBuffer());
    const tail = new Uint8Array(await blob.slice(Math.max(0, blob.size - 64)).arrayBuffer());
    let hex = '';
    for (const b of head) hex += b.toString(16).padStart(2, '0');
    hex += ':';
    for (const b of tail) hex += b.toString(16).padStart(2, '0');
    return `image:${type}:${blob.size}:${hex}`;
  }

  async function readLocalClipboard() {
    if (!navigator.clipboard) return null;
    try {
      if (navigator.clipboard.read) {
        const items = await navigator.clipboard.read();
        for (const item of items) {
          const imgType =
            item.types.find((type) => type === 'image/png') ||
            item.types.find((type) => type === 'image/jpeg') ||
            item.types.find((type) => type.startsWith('image/'));
          if (imgType) {
            const blob = await item.getType(imgType);
            const ext = mimeToExt(imgType);
            const file = new File([blob], `clipboard-${Date.now()}.${ext}`, { type: imgType });
            return { kind: 'files', files: [file], sig: await imageSig(blob, imgType) };
          }
        }
        for (const item of items) {
          if (item.types.includes('text/html')) {
            const html = await (await item.getType('text/html')).text();
            let text = '';
            if (item.types.includes('text/plain')) {
              text = await (await item.getType('text/plain')).text();
            } else if (navigator.clipboard.readText) {
              try { text = await navigator.clipboard.readText(); } catch {}
            }
            if (html && (hasHtmlMedia(html) || !text)) {
              return { kind: 'html', html, text, sig: htmlSig(html, text) };
            }
          }
        }
      }
      const text = await navigator.clipboard.readText();
      if (text) return { kind: 'text', text, sig: textSig(text) };
      return { kind: 'empty', sig: '' };
    } catch {
      return null;
    }
  }

  async function fetchClipboardJson(method = 'GET', body, signal) {
    const response = await fetch('api/clipboard', {
      method,
      cache: 'no-store',
      headers: body === undefined ? {} : { 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
      signal,
    });
    const text = await response.text();
    let data;
    try {
      data = text ? JSON.parse(text) : {};
    } catch {
      throw new Error(localizeUnexpectedResponse(response.status));
    }
    if (!response.ok) {
      const error = new Error(localizeError(data.error, data.code, response.status));
      error.status = response.status;
      error.code = data.code;
      throw error;
    }
    return data;
  }

  async function commitDroppedFiles(files, autoPaste, stageInteractionSeq) {
    const payload = { files };
    const commitSess = activeSessionKey();
    const sameSession = Boolean(
      commitSess && autoPaste?.sessionKey && commitSess === autoPaste.sessionKey,
    );
    const interacted = Boolean(
      autoPaste && stageInteractionSeq !== autoPaste.interactionSeq,
    );
    const windowTrack = autoPaste?.windowTrack || null;
    if (autoPaste && sameSession && (!interacted || windowTrack)) {
      payload.paste = true;
      payload.x = autoPaste.x;
      payload.y = autoPaste.y;
      if (autoPaste.display) payload.display = autoPaste.display;
      if (windowTrack) {
        payload.windowId = windowTrack.windowId;
        payload.relX = windowTrack.relX;
        payload.relY = windowTrack.relY;
        payload.winW = windowTrack.winW;
        payload.winH = windowTrack.winH;
        payload.interacted = interacted;
      }
    }
    const commitVersion = ++remoteClipboardVersion;
    cancelPendingClipboardWrite();
    pendingRemoteAfterPost = false;
    pendingRemoteAfterPostSessionKey = null;
    clipboardGetDirty = false;
    try { clipboardGetAbort?.abort(); } catch {}
    const commitRes = await api('/api/clipboard', 'POST', payload);
    if (commitSess && activeSessionKey() === commitSess && commitVersion === remoteClipboardVersion) {
      remoteOwnsClipboard = false;
      leftSinceRemoteOwnership = false;
    }
    return Boolean(commitRes?.pasted || commitRes?.dropped || commitRes?.pending);
  }

  async function syncClipboardBeforePaste(pastedPayload) {
    const sessKey = activeSessionKey();
    if (!sessKey) return false;
    if (typeof pastedPayload?.then === 'function') {
      pastedPayload = await pastedPayload;
      if (activeSessionKey() !== sessKey) return false;
      if (pastedPayload?.cancelled) return false;
    }
    await localSnapshot;
    if (activeSessionKey() !== sessKey) return false;
    if (remoteOwnsClipboard && !leftSinceRemoteOwnership) {
      await flushPendingClipboardWrite(sessKey);
      if (activeSessionKey() !== sessKey) return false;
      return true;
    }
    cancelPendingClipboardWrite();
    let local;
    if (pastedPayload !== undefined) {
      if (pastedPayload?.kind === 'files' && pastedPayload.files?.length > 0) {
        const { files } = pastedPayload;
        const sig =
          files.length === 1 && files[0].type?.startsWith('image/')
            ? await imageSig(files[0], files[0].type)
            : filesSig(files);
        local = { kind: 'files', files, sig };
      } else if (pastedPayload?.kind === 'html' && pastedPayload.html) {
        const text = pastedPayload.text || '';
        local = { kind: 'html', html: pastedPayload.html, text, sig: htmlSig(pastedPayload.html, text) };
      } else if (pastedPayload?.kind === 'text' && pastedPayload.text) {
        local = { kind: 'text', text: pastedPayload.text, sig: textSig(pastedPayload.text) };
      } else {
        local = { kind: 'empty', sig: '' };
      }
    } else {
      local = await readLocalClipboard();
    }
    if (activeSessionKey() !== sessKey) return false;
    if (!local || local.kind === 'empty') return true;
    if (remoteOwnsClipboard && !leftSinceRemoteOwnership) return true;
    if (lastLocalSig !== null && local.sig === lastLocalSig) return true;

    const runPost = async () => {
      if (activeSessionKey() !== sessKey) return false;
      await localSnapshot;
      if (clipboardWriteInFlight) {
        try { await clipboardWriteInFlight; } catch {}
      }
      if (activeSessionKey() !== sessKey) return false;
      if (remoteOwnsClipboard && !leftSinceRemoteOwnership) return true;
      if (lastLocalSig !== null && local.sig === lastLocalSig) return true;

      const postVersion = ++remoteClipboardVersion;
      cancelPendingClipboardWrite();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      inFlightPostSig = local.sig;
      inFlightPostEchoConsumed = false;
      clipboardPostSessionKey = sessKey;
      clipboardPostInFlight++;
      try {
        if (local.kind === 'files') {
          await uploadPastedFiles(local.files);
        } else if (local.kind === 'html') {
          await fetchClipboardJson('POST', { html: local.html, text: local.text });
        } else if (local.kind === 'text') {
          await fetchClipboardJson('POST', { text: local.text });
        }
        if (activeSessionKey() !== sessKey) return false;
        if (postVersion === remoteClipboardVersion) {
          remoteOwnsClipboard = false;
          leftSinceRemoteOwnership = false;
          lastLocalSig = local.sig;
          if (!inFlightPostEchoConsumed) expectPostEcho(local.sig);
        }
        return true;
      } catch (err) {
        if (activeSessionKey() === sessKey) {
          showTransferToast(err.message, { autoHideMs: 4000 });
        }
        return false;
      } finally {
        if (inFlightPostSig === local.sig) {
          inFlightPostSig = null;
          inFlightPostEchoConsumed = false;
        }
        clipboardPostInFlight--;
        if (clipboardPostInFlight === 0) {
          clipboardPostSessionKey = null;
          if (pendingRemoteAfterPost) {
            const targetSess = pendingRemoteAfterPostSessionKey;
            const targetVersion = pendingRemoteAfterPostVersion;
            pendingRemoteAfterPost = false;
            pendingRemoteAfterPostSessionKey = null;
            if (targetSess && activeSessionKey() === targetSess && targetVersion === remoteClipboardVersion) {
              void scheduleClipboardGet(targetSess);
            }
          }
        }
      }
    };

    const next = clipboardPostChain.then(runPost, runPost);
    clipboardPostChain = next.then(() => {}, () => {});
    return next;
  }

  function snapshotLocalForRemoteOwnership(version) {
    remoteOwnsClipboard = true;
    leftSinceRemoteOwnership = Boolean(document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus()));
    localSnapshot = (async () => {
      const local = await readLocalClipboard();
      if (version === remoteClipboardVersion && local && local.kind !== 'empty') {
        lastLocalSig = local.sig;
      }
    })();
  }

  function scheduleRemoteClipboardWrite(text, version, sessKey) {
    cancelPendingClipboardWrite();
    const cur = activeSessionKey();
    if (!cur || (sessKey && cur !== sessKey)) return;
    if (version !== remoteClipboardVersion || typeof text !== 'string') return;
    if (isPostInFlightFor(cur)) return;
    const sig = textSig(text);
    if (consumeExpectedEcho(sig, cur)) return;
    clearPendingEchoes();
    remoteOwnsClipboard = true;
    leftSinceRemoteOwnership = Boolean(document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus()));
    pendingClipboardWrite = { text, version, sessKey: cur };
    clipboardWriteTimer = setTimeout(() => {
      clipboardWriteTimer = null;
      if (activeSessionKey() !== cur) {
        pendingClipboardWrite = null;
        return;
      }
      void drainClipboardWrites();
    }, 25);
  }

  async function applyRemoteClipboardText(text, version, sessKey) {
    const cur = activeSessionKey();
    if (!cur || (sessKey && cur !== sessKey)) return;
    if (version !== remoteClipboardVersion || typeof text !== 'string') return;
    if (isPostInFlightFor(cur)) return;
    const sig = textSig(text);
    const showCopyToast = () => showTransferToast(t('transfer.copiedOn', { name: getHostName() }), {
      actionLabel: t('transfer.copy'),
      onAction: () => {
        if (activeSessionKey() !== cur || version !== remoteClipboardVersion) return;
        cancelPendingClipboardWrite();
        pendingClipboardWrite = { text, version, sessKey: cur };
        void drainClipboardWrites();
      },
      autoHideMs: 5000,
    });
    if (!navigator.clipboard?.writeText || document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus())) {
      snapshotLocalForRemoteOwnership(version);
      if (navigator.clipboard?.writeText) showCopyToast();
      return;
    }
    try {
      await navigator.clipboard.writeText(text);
      if (activeSessionKey() === cur && version === remoteClipboardVersion) {
        remoteOwnsClipboard = false;
        leftSinceRemoteOwnership = false;
        lastLocalSig = sig;
      }
    } catch {
      if (activeSessionKey() !== cur || version !== remoteClipboardVersion) return;
      snapshotLocalForRemoteOwnership(version);
      showCopyToast();
    }
  }

  function scheduleClipboardGet(sessKey) {
    const cur = sessKey || activeSessionKey();
    if (!cur) return Promise.resolve();
    if (clipboardGetInFlight) {
      clipboardGetDirty = true;
      return clipboardGetInFlight;
    }
    const run = (async () => {
      while (true) {
        if (activeSessionKey() !== cur) break;
        clipboardGetDirty = false;
        const version = remoteClipboardVersion;
        const controller = new AbortController();
        clipboardGetAbort = controller;
        let data;
        try {
          data = await fetchClipboardJson('GET', undefined, controller.signal);
        } catch (err) {
          if (err?.name !== 'AbortError' && activeSessionKey() === cur && version === remoteClipboardVersion) {
            showTransferToast(err.message, { autoHideMs: 4000 });
          }
          if (!clipboardGetDirty || activeSessionKey() !== cur) break;
          continue;
        } finally {
          if (clipboardGetAbort === controller) clipboardGetAbort = null;
        }
        if (activeSessionKey() !== cur) break;
        if (clipboardGetDirty) continue;
        if (version === remoteClipboardVersion && typeof data?.text === 'string') {
          scheduleRemoteClipboardWrite(data.text, version, cur);
        }
        if (!clipboardGetDirty) break;
      }
    })();
    clipboardGetInFlight = run;
    run.finally(() => {
      if (clipboardGetInFlight === run) {
        clipboardGetInFlight = null;
        if (clipboardGetDirty && activeSessionKey()) {
          void scheduleClipboardGet();
        }
      }
    });
    return run;
  }

  async function handleRemoteMessage(msg) {
    const sessKey = activeSessionKey();
    if (!sessKey) return;
    if (msg.type === 'clipboard-rich') {
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
      return;
    }
    if (msg.type === 'clipboard-file') {
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
    }
    if (msg.type === 'clipboard-text') {
      if (isPostInFlightFor(sessKey)) {
        if (typeof msg.text !== 'string' || !consumeExpectedEcho(textSig(msg.text), sessKey)) {
          pendingRemoteAfterPost = true;
          pendingRemoteAfterPostSessionKey = sessKey;
          pendingRemoteAfterPostVersion = remoteClipboardVersion;
        }
        return;
      }
      cancelPendingClipboardWrite();
      const version = ++remoteClipboardVersion;
      if (msg.fetch === true && typeof msg.text !== 'string') {
        await scheduleClipboardGet(sessKey);
        return;
      }
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      scheduleRemoteClipboardWrite(msg.text, version, sessKey);
      return;
    }
    if (msg.type === 'clipboard-file' && msg.token && msg.name) {
      const label = t('transfer.downloadLabel', { name: msg.name, size: formatBytes(msg.size) });
      showTransferToast(label, {
        actionLabel: t('transfer.download'),
        onAction: () => {
          const link = document.createElement('a');
          link.href = 'api/files/download?token=' + encodeURIComponent(msg.token);
          link.download = msg.name;
          document.body.append(link);
          link.click();
          link.remove();
          hideTransferToast();
        },
        autoHideMs: 12000,
      });
    }
  }

  function noteRemoteClipboardAction() {
    if (!activeSessionKey()) return;
    cancelPendingClipboardWrite();
    pendingRemoteAfterPost = false;
    pendingRemoteAfterPostSessionKey = null;
    clipboardGetDirty = false;
    try { clipboardGetAbort?.abort(); } catch {}
    snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
  }

  return { activeSessionKey, commitDroppedFiles, syncClipboardBeforePaste, noteRemoteClipboardAction, handleRemoteMessage };
}
