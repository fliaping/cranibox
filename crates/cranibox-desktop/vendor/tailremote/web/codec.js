// H.264 level limits, in macroblocks per frame and macroblocks per second.
const levels = [
  [0x1f, 3600, 108000], [0x20, 5120, 216000], [0x28, 8192, 245760],
  [0x2a, 8704, 522240], [0x32, 22080, 589824], [0x33, 36864, 983040],
  [0x34, 36864, 2073600],
];

// HEVC Main levels through 6.2 (8K@120), in luma samples.
const hevcLevels = [
  [30, 36864, 552960], [60, 122880, 3686400], [63, 245760, 7372800],
  [90, 552960, 16588800], [93, 983040, 33177600], [120, 2228224, 66846720],
  [123, 2228224, 133693440], [150, 8912896, 267386880], [153, 8912896, 534773760],
  [156, 8912896, 1069547520], [180, 35651584, 1069547520], [183, 35651584, 2139095040],
  [186, 35651584, 4278190080],
];

function fittedSize(width, height, fps, blockSize, frame, second, maxSide = Infinity) {
  const srcW = Math.max(2, Math.floor(width / 2) * 2);
  const srcH = Math.max(2, Math.floor(height / 2) * 2);
  const budget = Math.min(frame, Math.floor(second / fps));
  const fits = (w, h) =>
    Math.ceil(w / blockSize) * Math.ceil(h / blockSize) <= budget && Math.max(w, h) <= maxSide;
  if (fits(srcW, srcH)) return [srcW, srcH];
  let low = 0, high = 1;
  for (let i = 0; i < 40; i++) {
    const scale = (low + high) / 2;
    const w = Math.max(2, Math.floor((srcW * scale) / 2) * 2);
    const h = Math.max(2, Math.floor((srcH * scale) / 2) * 2);
    if (fits(w, h)) low = scale; else high = scale;
  }
  return [
    Math.max(2, Math.floor((srcW * low) / 2) * 2),
    Math.max(2, Math.floor((srcH * low) / 2) * 2),
  ];
}

const MC_CACHE_KEY = 'tr.mc.v1';

function readMediaCapCache() {
  try {
    const raw = localStorage.getItem(MC_CACHE_KEY);
    if (!raw) return { ua: navigator.userAgent, map: {} };
    const parsed = JSON.parse(raw);
    if (parsed && parsed.ua === navigator.userAgent && parsed.map && typeof parsed.map === 'object') {
      return parsed;
    }
  } catch {}
  return { ua: navigator.userAgent, map: {} };
}

async function cachedDecodingCheck(key, video, predicate) {
  const cache = readMediaCapCache();
  if (typeof cache.map[key] === 'boolean') return cache.map[key];
  const info = await navigator.mediaCapabilities.decodingInfo({ type: 'webrtc', video }).catch(() => null);
  if (!info) return false;
  const ok = Boolean(predicate(info));
  try {
    const fresh = readMediaCapCache();
    fresh.map[key] = ok;
    localStorage.setItem(MC_CACHE_KEY, JSON.stringify(fresh));
  } catch {}
  return ok;
}

function hasCompatibleHEVC(receiverCodecs) {
  for (const { mimeType, sdpFmtpLine = '' } of receiverCodecs) {
    if (mimeType.toLowerCase() !== 'video/h265') continue;
    const fmtp = new Map(sdpFmtpLine.toLowerCase().split(';').map((field) => field.trim().split('=')));
    // RFC 7798 defaults: Main profile, Main tier, single RTP stream.
    if ((fmtp.get('profile-id') ?? '1') === '1' &&
        (fmtp.get('tier-flag') ?? '0') === '0' &&
        (fmtp.get('tx-mode') ?? 'srst') === 'srst') {
      return true;
    }
  }
  return false;
}

export async function probeHEVCLevel(display, fps, requirePowerEfficient = true) {
  if (!navigator.mediaCapabilities?.decodingInfo) return null;
  const { pixelWidth: width, pixelHeight: height } = display;
  const pixels = width * height;
  const targetIdx = hevcLevels.findIndex(([, frame, second]) =>
    pixels <= frame && pixels * fps <= second && Math.max(width, height) <= Math.sqrt(frame * 8));
  const maxIdx = targetIdx === -1 ? hevcLevels.length - 1 : targetIdx;

  // Probe the actual decoder from the level needed for this display down to the highest
  // supported level, without capping to Chrome's conservative SDP level-id=93 default.
  const prefix = requirePowerEfficient ? 'hevc' : 'hevc-s';
  for (let i = maxIdx; i >= 0; i--) {
    const [level, frame, second] = hevcLevels[i];
    const [w, h] = fittedSize(width, height, fps, 1, frame, second, Math.sqrt(frame * 8));
    const video = {
      contentType: 'video/H265;profile-id=1;tx-mode=SRST;level-id=' + level,
      width: w,
      height: h,
      framerate: fps,
      bitrate: Math.min(50000000, Math.round(w * h * fps * 0.12)),
    };
    const ok = await cachedDecodingCheck(
      `${prefix}:${level}:${w}x${h}@${fps}`,
      video,
      (info) => info.supported && info.smooth && (!requirePowerEfficient || info.powerEfficient)
    );
    if (ok) return level;
  }
  return null;
}

export async function supportsEfficientHEVC(hostCodecs, receiverCodecs, display, fps) {
  if (!hostCodecs.includes('H265') || !navigator.mediaCapabilities?.decodingInfo) return false;
  if (!hasCompatibleHEVC(receiverCodecs)) return false;

  const level = await probeHEVCLevel(display, fps, true);
  if (!level) return false;
  const entry = hevcLevels.find(([lvl]) => lvl === level);
  if (!entry) return false;
  const [, frame, second] = entry;
  const [w, h] = fittedSize(display.pixelWidth, display.pixelHeight, fps, 1, frame, second, Math.sqrt(frame * 8));
  // Avoid auto-selecting HEVC when the verified level would crush a >= 720p display below 720p.
  const minAcceptablePixels = Math.min(display.pixelWidth * display.pixelHeight, 1280 * 720);
  return w * h >= minAcceptablePixels;
}

function applyH264LevelUpgrades(sdp, replacements) {
  if (!replacements.size) return sdp;
  return sdp.split('\r\n').map((line) =>
    line.startsWith('a=fmtp:') && line.includes('packetization-mode=1') ?
      line.replace(/profile-level-id=([0-9a-f]{6})\b/i,
        (original, id) => replacements.has(id) ? 'profile-level-id=' + replacements.get(id) : original) : line
  ).join('\r\n');
}

function applyHEVCLevelUpgrade(sdp, h265PTs, verifiedLevel) {
  if (!verifiedLevel || !h265PTs.size) return sdp;
  return sdp.split('\r\n').map((line) => {
    const match = /^a=fmtp:(\d+)\s+(.*)$/.exec(line);
    if (!match || !h265PTs.has(match[1])) return line;
    const fmtp = new Map(match[2].toLowerCase().split(';').map((field) => field.trim().split('=')));
    if ((fmtp.get('profile-id') ?? '1') !== '1' ||
        (fmtp.get('tier-flag') ?? '0') !== '0' ||
        (fmtp.get('tx-mode') ?? 'srst') !== 'srst') {
      return line;
    }
    const currentLevel = Number(fmtp.get('level-id') ?? 93);
    if (verifiedLevel <= currentLevel) return line;
    if (/\blevel-id=\d+\b/i.test(line)) {
      return line.replace(/\blevel-id=\d+\b/i, 'level-id=' + verifiedLevel);
    }
    return `${line};level-id=${verifiedLevel}`;
  }).join('\r\n');
}

export async function setViewerOffer(pc, display, fps, codec) {
  const offer = await pc.createOffer();
  const normalizedCodec = String(codec || 'auto').toUpperCase();
  const wantH264 = normalizedCodec === 'AUTO' || normalizedCodec === 'H264';
  const wantH265 = normalizedCodec === 'AUTO' || normalizedCodec === 'H265' || normalizedCodec === 'HEVC';
  if ((!wantH264 && !wantH265) || !navigator.mediaCapabilities?.decodingInfo) {
    await pc.setLocalDescription(offer);
    return { hevcLevel: null };
  }

  const { pixelWidth: width, pixelHeight: height } = display;
  const replacements = new Map();
  let h264Work = Promise.resolve();
  if (wantH264) {
    const blocks = Math.ceil(width / 16) * Math.ceil(height / 16);
    const targetIdx = levels.findIndex(([, frame, second]) => blocks <= frame && blocks * fps <= second);
    const maxIdx = targetIdx === -1 ? levels.length - 1 : targetIdx;
    const targetLevel = levels[maxIdx][0];

    // Chrome's default H.264 offer advertises 720p30 even on 4K60 hardware.
    // Check the actual decoder for each H.264 profile shared with VideoToolbox.
    const profileIDs = new Set([...offer.sdp.matchAll(/profile-level-id=((?:42e0|640c|6400)[0-9a-f]{2})\b/gi)]
      .map((m) => m[1]));
    h264Work = Promise.all([...profileIDs].map(async (id) => {
      const currentLevel = parseInt(id.slice(-2), 16);
      if (currentLevel >= targetLevel) return;
      for (let i = maxIdx; i >= 0; i--) {
        const [lvl, frame, second] = levels[i];
        if (lvl <= currentLevel) break;
        const higher = id.slice(0, 4) + lvl.toString(16).padStart(2, '0');
        const [w, h] = fittedSize(width, height, fps, 16, frame, second);
        const video = { contentType: 'video/H264;packetization-mode=1;profile-level-id=' + higher,
          width: w, height: h, framerate: fps, bitrate: Math.min(50000000, Math.round(w * h * fps * 0.12)) };
        const ok = await cachedDecodingCheck(`h264:${higher}:${w}x${h}@${fps}`, video,
          (info) => info.supported && info.smooth);
        if (ok) {
          replacements.set(id, higher);
          break;
        }
      }
    }));
  }

  const h265PTs = new Set(
    wantH265
      ? [...offer.sdp.matchAll(/^a=rtpmap:(\d+)\s+(?:H265|HEVC)\/90000\b/gim)].map((m) => m[1])
      : []
  );
  const hevcWork = h265PTs.size
    ? probeHEVCLevel(display, fps, normalizedCodec === 'AUTO')
    : Promise.resolve(null);

  const [, verifiedHEVCLevel] = await Promise.all([h264Work, hevcWork]);

  const sdpWithH264 = applyH264LevelUpgrades(offer.sdp, replacements);
  const sdpWithBoth = applyHEVCLevelUpgrade(sdpWithH264, h265PTs, verifiedHEVCLevel);

  if (sdpWithBoth === offer.sdp) {
    await pc.setLocalDescription(offer);
    return { hevcLevel: verifiedHEVCLevel };
  }

  try {
    await pc.setLocalDescription({ type: offer.type, sdp: sdpWithBoth });
  } catch (error) {
    // Browsers that forbid configuring fmtp through the SDP use their own offer.
    if (error.name !== 'InvalidModificationError') throw error;
    if (sdpWithBoth !== sdpWithH264 && sdpWithH264 !== offer.sdp) {
      try {
        await pc.setLocalDescription({ type: offer.type, sdp: sdpWithH264 });
        return { hevcLevel: verifiedHEVCLevel };
      } catch (h264Error) {
        if (h264Error.name !== 'InvalidModificationError') throw h264Error;
      }
    }
    await pc.setLocalDescription(offer);
  }
  return { hevcLevel: verifiedHEVCLevel };
}

export function createJitterBufferController(pc, isActive) {
  let videoReceiver = null;
  let targetMs = null;
  let timer = null;
  const apply = (ms) => {
    if (!videoReceiver || targetMs === ms) return;
    targetMs = ms;
    if ('playoutDelayHint' in videoReceiver) videoReceiver.playoutDelayHint = ms === null ? null : ms / 1000;
    if ('jitterBufferTarget' in videoReceiver) videoReceiver.jitterBufferTarget = ms;
  };
  const stop = () => {
    if (timer) {
      clearTimeout(timer);
      timer = null;
    }
  };
  const probe = async () => {
    if (!isActive() || !videoReceiver || pc.connectionState !== 'connected') return;
    try {
      const report = await pc.getStats();
      if (!isActive()) return;
      let pair = null;
      for (const r of report.values()) {
        if (r.type === 'candidate-pair' && (r.selected || (r.nominated && r.state === 'succeeded'))) {
          pair = r;
          break;
        }
      }
      const rttMs = Number.isFinite(pair?.currentRoundTripTime) ? pair.currentRoundTripTime * 1000 : null;
      if (rttMs !== null) {
        if (rttMs >= 80) apply(50);
        else if (rttMs >= 20) apply(30);
        else if (rttMs < 3) apply(0);
        else if (rttMs < 15) apply(null);
      }
    } catch {}
  };
  const schedule = (delayMs, step = 0) => {
    stop();
    if (!isActive() || pc.connectionState !== 'connected') return;
    timer = setTimeout(async () => {
      timer = null;
      await probe();
      schedule(step === 0 ? 400 : (step === 1 ? 900 : 5000), step + 1);
    }, delayMs);
  };
  return {
    setReceiver(receiver) { videoReceiver = receiver || null; },
    start() { schedule(200, 0); },
    stop,
  };
}
