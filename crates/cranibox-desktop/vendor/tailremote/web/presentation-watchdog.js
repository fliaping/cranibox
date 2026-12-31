const DEFAULT_CHECK_INTERVAL_MS = 3000;
const DEFAULT_MIN_DECODED_DELTA = 10;

export function createPresentationWatchdog({
  video,
  isSessionActive,
  isSuppressed = () => false,
  expectContinuousFrames = false,
  readDiag,
  onResumeVideo,
  onRequestKeyframe,
  onReconnect,
  checkIntervalMs = DEFAULT_CHECK_INTERVAL_MS,
  minDecodedDelta = DEFAULT_MIN_DECODED_DELTA,
  getVisibilityState = () => (typeof document !== 'undefined' ? document.visibilityState : 'visible'),
  scheduleFrame = (cb) => (typeof requestAnimationFrame === 'function' ? requestAnimationFrame(cb) : setTimeout(cb, 16)),
  cancelFrame = (id) => (typeof cancelAnimationFrame === 'function' ? cancelAnimationFrame(id) : clearTimeout(id)),
}) {
  let running = false;
  let checking = false;
  let rebinding = false;
  let pendingRebindStream = null;
  let checkTimer = null;
  let rvfcHandle = null;
  let rebindRaf = null;
  let presentedFrames = 0;
  let prevDecoded = null;
  let prevPresented = null;
  let stage = 0;

  const hasRvfc = () => typeof video?.requestVideoFrameCallback === 'function';

  const cancelRvfc = () => {
    if (rvfcHandle !== null) {
      if (typeof video?.cancelVideoFrameCallback === 'function') {
        video.cancelVideoFrameCallback(rvfcHandle);
      }
      rvfcHandle = null;
    }
  };

  const scheduleRvfc = () => {
    if (!running || !hasRvfc() || rvfcHandle !== null || !isSessionActive()) return;
    rvfcHandle = video.requestVideoFrameCallback(onFrame);
  };

  const onFrame = () => {
    rvfcHandle = null;
    if (!running || !isSessionActive()) return;
    presentedFrames++;
    stage = 0;
    scheduleRvfc();
  };

  const restorePendingStream = () => {
    const stream = pendingRebindStream;
    pendingRebindStream = null;
    rebinding = false;
    if (rebindRaf !== null) {
      cancelFrame(rebindRaf);
      rebindRaf = null;
    }
    if (stream && running && isSessionActive() && !video.srcObject) {
      video.srcObject = stream;
    }
  };

  const reset = () => {
    restorePendingStream();
    prevDecoded = null;
    prevPresented = null;
    stage = 0;
  };

  const isEligible = () => (
    running &&
    isSessionActive() &&
    getVisibilityState() === 'visible' &&
    !video.paused &&
    Boolean(video.srcObject) &&
    !isSuppressed()
  );

  const check = async () => {
    if (!isEligible()) {
      if (!rebinding) reset();
      return;
    }
    if (checking) return;
    checking = true;
    try {
      const diag = await readDiag();
      if (!isEligible()) {
        if (!rebinding) reset();
        return;
      }
      if (!diag || typeof diag.framesDecoded !== 'number') return;
      const afterDecoded = diag.framesDecoded;
      const afterPresented = presentedFrames;
      if (prevDecoded === null || prevPresented === null) {
        prevDecoded = afterDecoded;
        prevPresented = afterPresented;
        return;
      }
      const deltaDecoded = afterDecoded - prevDecoded;
      const deltaPresented = afterPresented - prevPresented;
      prevDecoded = afterDecoded;
      prevPresented = afterPresented;
      if (deltaPresented > 0) {
        stage = 0;
        return;
      }
      // Only the dedicated KWin output promises frames on an idle desktop.
      // Give a stalled decoder a keyframe before replacing a live connection.
      if (expectContinuousFrames && afterDecoded > 0 && deltaDecoded === 0) {
        if (stage === 0) {
          stage = 1;
          onRequestKeyframe?.();
        } else {
          stop();
          onReconnect?.();
        }
        return;
      }
      if (deltaDecoded >= (expectContinuousFrames ? 1 : minDecodedDelta) && deltaPresented === 0) {
        if (stage === 0) {
          stage = 1;
          const activeStream = video.srcObject;
          pendingRebindStream = activeStream;
          rebinding = true;
          video.srcObject = null;
          cancelRvfc();
          rebindRaf = scheduleFrame(() => {
            rebindRaf = null;
            const stream = pendingRebindStream;
            pendingRebindStream = null;
            rebinding = false;
            if (!running || !isSessionActive()) return;
            if (stream && !video.srcObject) video.srcObject = stream;
            if (getVisibilityState() !== 'visible') return;
            scheduleRvfc();
            onResumeVideo?.();
          });
          onRequestKeyframe?.();
        } else if (stage === 1) {
          stage = 2;
          stop();
          onReconnect?.();
        }
      }
    } finally {
      checking = false;
    }
  };

  const start = () => {
    if (running || !hasRvfc()) return;
    running = true;
    rebinding = false;
    reset();
    scheduleRvfc();
    checkTimer = setInterval(check, checkIntervalMs);
  };

  const stop = () => {
    running = false;
    pendingRebindStream = null;
    rebinding = false;
    if (checkTimer !== null) {
      clearInterval(checkTimer);
      checkTimer = null;
    }
    if (rebindRaf !== null) {
      cancelFrame(rebindRaf);
      rebindRaf = null;
    }
    cancelRvfc();
    reset();
  };

  const onPause = () => {
    if (!rebinding) reset();
  };

  const onPlaying = () => {
    if (!running || !isSessionActive()) return;
    cancelRvfc();
    scheduleRvfc();
  };

  return {
    start,
    stop,
    reset,
    onPause,
    onPlaying,
  };
}

export function createVideoPlaybackController({
  video,
  stream,
  isActive,
  isSuppressed = () => false,
  wantsAudio,
  refreshSound,
  onBlocked,
}) {
  let autoplayBlocked = false;
  let playbackBlocked = false;
  let playInFlight = false;
  let playSeq = 0;

  const reportBlocked = () => {
    if (!isActive() || isSuppressed() || !video.paused || playInFlight) return;
    playbackBlocked = true;
    onBlocked?.();
  };

  const play = (userGesture = false) => {
    if (!isActive() || video.srcObject !== stream) return;
    if (!userGesture && (playbackBlocked || playInFlight)) return;
    if (userGesture) {
      playbackBlocked = false;
      autoplayBlocked = false;
    }
    video.muted = autoplayBlocked || !wantsAudio();
    refreshSound();
    const seq = ++playSeq;
    playInFlight = true;
    video.play().then(
      () => { if (seq === playSeq) playInFlight = false; },
      (err) => {
        if (!isActive() || seq !== playSeq) return;
        if (!video.muted) {
          autoplayBlocked = true;
          video.muted = true;
          refreshSound();
          if (video.srcObject !== stream || !video.paused) {
            playInFlight = false;
            return;
          }
          video.play().then(
            () => { if (seq === playSeq) playInFlight = false; },
            (mutedErr) => {
              if (seq !== playSeq) return;
              playInFlight = false;
              if (isActive() && mutedErr?.name === 'NotAllowedError') reportBlocked();
            },
          );
        } else {
          playInFlight = false;
          if (err?.name === 'NotAllowedError') reportBlocked();
        }
      },
    );
  };

  const applyAudio = () => {
    autoplayBlocked = false;
    playbackBlocked = false;
    playInFlight = false;
    ++playSeq;
    play();
    refreshSound();
  };

  const tryAutoUnmute = () => {
    if (!autoplayBlocked || playInFlight || !wantsAudio() || !video.muted) return;
    play(true);
  };

  return {
    play,
    applyAudio,
    tryAutoUnmute,
    isBlocked: () => playbackBlocked,
    isPlayInFlight: () => playInFlight,
    onPlaying: () => {
      playInFlight = false;
      playbackBlocked = false;
    },
  };
}
