import { api } from './api.js';
import { localizeError, t } from './i18n.js';

const $ = (id) => document.getElementById(id);

const MAX_CONCURRENT_UPLOADS = 2;
const SMALL_FILE_THRESHOLD = 5 * 1024 * 1024;
const TINY_JOB_MAX_BYTES = 10 * 1024 * 1024;
const TINY_JOB_MAX_FILES = 5;
const QUEUE_PROMOTE_MS = 500;
const DONE_AUTO_DISMISS_MS = 4000;

export function formatBytes(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

function formatSpeed(bps) {
  if (!Number.isFinite(bps) || bps <= 0) return '';
  return formatBytes(bps) + '/s';
}

function formatEta(sec) {
  if (!Number.isFinite(sec) || sec <= 0) return '';
  const s = Math.max(1, Math.round(sec));
  if (s < 60) return t('transfer.etaSeconds', { s });
  return t('transfer.etaMinutes', { m: Math.floor(s / 60), s: s % 60 });
}

function makeTransferId() {
  return `tr-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
}

function sendUploadXhr({ file, isDir = false, name = '', relPath, destination, destPath = '', transferId, onProgress, onRegister }) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    if (onRegister) onRegister(xhr);
    xhr.open('POST', 'api/files/upload');
    const leafName = isDir ? (name || 'folder') : (file?.name || name || 'file');
    xhr.setRequestHeader('X-Filename', encodeURIComponent(leafName));
    if (isDir) xhr.setRequestHeader('X-Entry-Type', 'directory');
    if (relPath) xhr.setRequestHeader('X-Relative-Path', encodeURIComponent(relPath));
    if (transferId) xhr.setRequestHeader('X-Transfer-Id', transferId);
    xhr.setRequestHeader('X-Destination', destination);
    if (destination === 'folder' && destPath) {
      xhr.setRequestHeader('X-Destination-Path', encodeURIComponent(destPath));
    }
    xhr.upload.onprogress = (e) => {
      if (onProgress && e.lengthComputable) onProgress(e.loaded, e.total);
    };
    xhr.onload = () => {
      if (xhr.status >= 200 && xhr.status < 300) {
        try {
          resolve(JSON.parse(xhr.responseText));
        } catch {
          resolve({ name: leafName, path: relPath || leafName });
        }
      } else {
        let message = t('transfer.uploadFailed');
        try {
          const parsed = JSON.parse(xhr.responseText);
          if (parsed?.error) message = localizeError(parsed.error, parsed.code, xhr.status);
        } catch {}
        reject(new Error(message));
      }
    };
    xhr.onerror = () => reject(new Error(t('transfer.networkError')));
    xhr.onabort = () => reject(Object.assign(new Error(t('transfer.cancelled')), { aborted: true }));
    xhr.send(isDir ? null : file);
  });
}

export async function uploadPastedFiles(files) {
  const transferId = makeTransferId();
  const uploadedPaths = [];
  for (const file of files) {
    const res = await sendUploadXhr({
      file,
      relPath: '',
      destination: 'clipboard',
      transferId,
    });
    uploadedPaths.push(res?.path || `${transferId}/${res?.name || file.name}`);
  }
  if (uploadedPaths.length > 0) {
    await api('/api/clipboard', 'POST', { files: uploadedPaths });
  }
}

export function createTransferQueue(showTransferToast, commitDroppedFiles) {
  const jobs = [];
  let nextJobId = 0;
  let activeUploads = 0;
  let queueCollapsed = false;
  let renderScheduled = false;

  const queueEl = $('transferQueue');
  const queueTitleEl = $('transferQueueTitle');
  const queueListEl = $('transferQueueList');
  const queueToggleEl = $('transferQueueToggle');

  if (queueToggleEl) {
    queueToggleEl.onclick = () => {
      queueCollapsed = !queueCollapsed;
      queueEl.classList.toggle('collapsed', queueCollapsed);
      queueToggleEl.setAttribute('aria-expanded', String(!queueCollapsed));
      queueToggleEl.setAttribute('aria-label', queueCollapsed ? t('transfer.expand') : t('transfer.collapse'));
    };
  }

  function destinationBadgeLabel(job) {
    if (job.destination === 'folder' && job.targetLabel) return job.targetLabel;
    if (job.destination === 'desktop') return t('drop.desktop.title');
    if (job.destination === 'clipboard') return job.autoPaste?.appLabel || t('drop.clipboard.title');
    return t('drop.downloads.title');
  }

  function destinationDoneLabel(job) {
    if (job.destination === 'folder' && job.targetLabel) return t('transfer.savedToFolder', { name: job.targetLabel });
    if (job.destination === 'desktop') return t('transfer.savedToDesktop');
    if (job.destination === 'clipboard') return t('transfer.copiedToClipboard');
    return t('transfer.savedToDownloads');
  }

  function jobSummaryName(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1) {
      return roots[0].isDir ? `${roots[0].name}/` : roots[0].name;
    }
    return t('transfer.fileCount', { count: job.items.length });
  }

  function jobTitle(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1 && !roots[0].isDir && job.items.length === 1) {
      return roots[0].name;
    }
    if (roots.length === 1 && roots[0].isDir) {
      return t('transfer.folderProgress', {
        name: roots[0].name,
        done: job.completedFiles,
        total: job.items.length,
      });
    }
    return t('transfer.multiProgress', {
      count: roots.length,
      done: job.completedFiles,
      total: job.items.length,
    });
  }

  function toastDoneMessage(job) {
    const summary = jobSummaryName(job);
    if (job.destination === 'folder' && job.targetLabel) {
      return t('transfer.toastSavedFolder', { name: job.targetLabel, summary });
    }
    if (job.destination === 'desktop') return t('transfer.toastSavedDesktop', { summary });
    if (job.destination === 'clipboard') {
      if (job.autoPaste) {
        if (job.pasted) return t('transfer.toastPastedInto', { name: job.autoPaste.appLabel, summary });
        return t('transfer.toastPasteManual', { shortcut: job.autoPaste.pasteShortcut || 'Ctrl+V' });
      }
      return t('transfer.toastCopiedClipboard', { summary });
    }
    return t('transfer.toastSavedDownloads', { summary });
  }

  function removeJob(job) {
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    const idx = jobs.indexOf(job);
    if (idx !== -1) jobs.splice(idx, 1);
    scheduleRenderQueue();
  }

  function cancelJob(job) {
    if (job.status === 'committing') return;
    if (job.status !== 'queued' && job.status !== 'running') {
      removeJob(job);
      return;
    }
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    job.status = 'cancelled';
    for (const item of job.items) {
      if (item.status === 'pending') item.status = 'cancelled';
    }
    for (const xhr of Array.from(job.xhrs)) {
      try { xhr.abort(); } catch {}
    }
    job.xhrs.clear();
    scheduleRenderQueue();
    pumpScheduler();
  }

  function scheduleRenderQueue() {
    if (renderScheduled) return;
    renderScheduled = true;
    requestAnimationFrame(() => {
      renderScheduled = false;
      renderQueue();
    });
  }

  function renderQueue() {
    if (!queueEl || !queueListEl) return;
    const visible = jobs.filter((j) => j.showInQueue);
    if (visible.length === 0) {
      queueEl.hidden = true;
      queueListEl.textContent = '';
      return;
    }
    queueEl.hidden = false;
    const activeCount = visible.filter((j) => j.status === 'running' || j.status === 'committing').length;
    queueTitleEl.textContent = activeCount > 0
      ? t('transfer.queueTitle', { active: activeCount })
      : t('transfer.queueDone');

    const frag = document.createDocumentFragment();
    for (const job of visible) {
      const row = document.createElement('div');
      row.className = `tqRow status-${job.status}`;

      const top = document.createElement('div');
      top.className = 'tqTop';

      const badge = document.createElement('span');
      badge.className = `tqBadge dest-${job.destination}`;
      badge.textContent = destinationBadgeLabel(job);

      const title = document.createElement('span');
      title.className = 'tqTitle';
      title.textContent = jobTitle(job);
      title.title = title.textContent;

      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'tqCancel';
      btn.textContent = '×';
      if (job.status === 'committing') {
        btn.disabled = true;
        btn.hidden = true;
      } else {
        btn.setAttribute('aria-label', job.status === 'running' ? t('transfer.cancel') : t('toast.dismiss'));
        btn.onclick = () => cancelJob(job);
      }

      top.append(badge, title, btn);

      const pct = job.totalBytes > 0
        ? Math.min(100, Math.round((job.uploadedBytes / job.totalBytes) * 100))
        : (job.status === 'done' || job.status === 'committing'
          ? 100
          : Math.round((job.completedFiles / Math.max(1, job.items.length)) * 100));

      const track = document.createElement('div');
      track.className = 'tqTrack';
      const fill = document.createElement('div');
      fill.className = 'tqFill';
      fill.style.width = `${job.status === 'done' || job.status === 'committing' ? 100 : pct}%`;
      track.append(fill);

      const meta = document.createElement('div');
      meta.className = 'tqMeta';
      const metaLeft = document.createElement('span');
      const metaRight = document.createElement('span');
      metaRight.className = 'tqMetaRight';

      if (job.status === 'running' || job.status === 'committing') {
        const sizeStr = job.totalBytes > 0
          ? `${formatBytes(job.uploadedBytes)} / ${formatBytes(job.totalBytes)}`
          : `${job.completedFiles}/${job.items.length}`;
        metaLeft.textContent = `${pct}% · ${sizeStr}`;
        const parts = [];
        const spd = formatSpeed(job.speedBps);
        const eta = formatEta(job.etaSec);
        if (spd) parts.push(spd);
        if (eta) parts.push(eta);
        metaRight.textContent = parts.join(' · ');
      } else if (job.status === 'done') {
        metaLeft.textContent = destinationDoneLabel(job);
        metaRight.textContent = formatBytes(job.totalBytes);
      } else if (job.status === 'cancelled') {
        metaLeft.textContent = t('transfer.cancelled');
      } else {
        metaLeft.textContent = job.errorMessage || t('transfer.uploadFailed');
      }

      meta.append(metaLeft, metaRight);
      row.append(top, track, meta);
      frag.append(row);
    }
    queueListEl.replaceChildren(frag);
  }

  function updateJobProgress(job) {
    let uploaded = 0;
    for (const item of job.items) uploaded += item.uploadedBytes;
    job.uploadedBytes = Math.min(job.totalBytes, uploaded);

    const now = performance.now();
    const dtMs = now - job.lastSampleAt;
    if (dtMs >= 250) {
      const deltaBytes = Math.max(0, job.uploadedBytes - job.lastSampleBytes);
      const instBps = (deltaBytes * 1000) / dtMs;
      job.speedBps = job.speedBps === 0 ? instBps : (job.speedBps * 0.7 + instBps * 0.3);
      job.lastSampleAt = now;
      job.lastSampleBytes = job.uploadedBytes;
      const remaining = Math.max(0, job.totalBytes - job.uploadedBytes);
      job.etaSec = job.speedBps > 0 ? remaining / job.speedBps : null;
    }
    if (job.showInQueue) scheduleRenderQueue();
  }

  async function finalizeJob(job) {
    if (job.status !== 'running') return;
    clearTimeout(job.queueTimer);

    if (job.destination === 'clipboard' && job.failedFiles === 0 && job.clipboardPaths.size > 0) {
      job.status = 'committing';
      if (job.showInQueue) scheduleRenderQueue();
      try {
        job.pasted = await commitDroppedFiles(Array.from(job.clipboardPaths), job.autoPaste);
      } catch (err) {
        job.failedFiles++;
        job.errorMessage = err.message;
      }
    }

    if (job.status !== 'running' && job.status !== 'committing') return;

    if (job.failedFiles > 0) {
      job.status = 'error';
      job.showInQueue = true;
      scheduleRenderQueue();
      return;
    }

    job.status = 'done';
    job.uploadedBytes = job.totalBytes;
    job.etaSec = 0;

    if (!job.showInQueue) {
      removeJob(job);
      showTransferToast(toastDoneMessage(job), { autoHideMs: 2500 });
    } else {
      scheduleRenderQueue();
      job.dismissTimer = setTimeout(() => removeJob(job), DONE_AUTO_DISMISS_MS);
    }
  }

  function pickNextPendingItem() {
    let best = null;
    for (const job of jobs) {
      if (job.status !== 'running') continue;
      for (const item of job.items) {
        if (item.status !== 'pending') continue;
        if (!best) {
          best = { job, item };
          continue;
        }
        const candSmall = item.size < SMALL_FILE_THRESHOLD;
        const bestSmall = best.item.size < SMALL_FILE_THRESHOLD;
        if (candSmall !== bestSmall) {
          if (candSmall) best = { job, item };
          continue;
        }
        if (item.size < best.item.size) {
          best = { job, item };
        }
      }
    }
    return best;
  }

  function pumpScheduler() {
    while (activeUploads < MAX_CONCURRENT_UPLOADS) {
      const next = pickNextPendingItem();
      if (!next) break;
      const { job, item } = next;
      item.status = 'uploading';
      activeUploads++;

      let xhrRef = null;
      sendUploadXhr({
        file: item.file,
        isDir: Boolean(item.isDir),
        name: item.name,
        relPath: item.relPath,
        destination: job.destination,
        destPath: job.destPath,
        transferId: job.transferId,
        onRegister: (xhr) => {
          xhrRef = xhr;
          job.xhrs.add(xhr);
        },
        onProgress: (loaded) => {
          if (job.status !== 'running') return;
          item.uploadedBytes = item.size > 0 ? Math.min(item.size, loaded) : loaded;
          updateJobProgress(job);
        },
      })
        .then((res) => {
          if (job.status !== 'running') return;
          item.status = 'done';
          item.uploadedBytes = item.size;
          job.completedFiles++;
          if (job.destination === 'clipboard') {
            if (item.isTopDir) {
              job.clipboardPaths.add(`${job.transferId}/${item.topLevel}`);
            } else {
              const stored = res?.path || `${job.transferId}/${res?.name || item.file.name}`;
              job.clipboardPaths.add(stored);
            }
          }
          updateJobProgress(job);
        })
        .catch((err) => {
          if (err?.aborted || job.status !== 'running') return;
          item.status = 'error';
          job.failedFiles++;
          if (!job.errorMessage) job.errorMessage = err.message;
          updateJobProgress(job);
        })
        .finally(() => {
          if (xhrRef) job.xhrs.delete(xhrRef);
          activeUploads = Math.max(0, activeUploads - 1);
          if (job.status === 'running' && job.completedFiles + job.failedFiles >= job.items.length) {
            void finalizeJob(job);
          }
          pumpScheduler();
        });
    }
  }

  function enqueueDropJob(items, topLevelNames, destination, { destPath = '', targetLabel = '', autoPaste = null } = {}) {
    const totalBytes = items.reduce((sum, it) => sum + it.size, 0);
    const now = performance.now();
    const isLargeOrMany = totalBytes >= TINY_JOB_MAX_BYTES || items.length >= TINY_JOB_MAX_FILES;

    const job = {
      id: ++nextJobId,
      transferId: makeTransferId(),
      destination,
      destPath,
      targetLabel,
      autoPaste,
      pasted: false,
      items,
      topLevelNames,
      totalBytes,
      uploadedBytes: 0,
      completedFiles: 0,
      failedFiles: 0,
      status: 'running',
      errorMessage: '',
      startedAt: now,
      lastSampleAt: now,
      lastSampleBytes: 0,
      speedBps: 0,
      etaSec: null,
      xhrs: new Set(),
      clipboardPaths: new Set(),
      showInQueue: isLargeOrMany,
      queueTimer: null,
      dismissTimer: null,
    };

    jobs.push(job);
    if (isLargeOrMany) {
      scheduleRenderQueue();
    } else {
      job.queueTimer = setTimeout(() => {
        if (job.status === 'running') {
          job.showInQueue = true;
          scheduleRenderQueue();
        }
      }, QUEUE_PROMOTE_MS);
    }
    pumpScheduler();
  }

  return enqueueDropJob;
}
