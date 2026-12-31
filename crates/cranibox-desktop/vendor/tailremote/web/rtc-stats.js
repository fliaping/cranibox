export function findSelectedCandidatePair(stats) {
  if (!stats) return null;
  let selectedPairId = null;
  let fallbackPair = null;
  for (const r of stats.values()) {
    if (r.type === 'transport' && r.selectedCandidatePairId) {
      selectedPairId = r.selectedCandidatePairId;
    } else if (r.type === 'candidate-pair' && (r.selected || (!fallbackPair && r.nominated && r.state === 'succeeded'))) {
      fallbackPair = r;
    }
  }
  return (selectedPairId && stats.get?.(selectedPairId)) || fallbackPair;
}

export function summarizeRtcStats(stats) {
  if (!stats) return null;
  let rxBytes = 0;
  let decFrames = 0;
  let selectedPairId = null;
  let bestPair = null;
  let bestRank = -1;
  const local = new Set();
  const remote = new Set();
  const pairRank = (p) => {
    if (p.selected) return 6;
    if (p.nominated && p.state === 'succeeded') return 5;
    if (p.state === 'succeeded') return 4;
    if (p.nominated) return 3;
    if (p.state === 'in-progress') return 2;
    if (p.state === 'failed') return 1;
    return 0;
  };
  for (const r of stats.values()) {
    if (r.type === 'inbound-rtp' && (r.kind === 'video' || r.mediaType === 'video')) {
      rxBytes = Number(r.bytesReceived || 0);
      decFrames = Number(r.framesDecoded || 0);
    } else if (r.type === 'transport' && r.selectedCandidatePairId) {
      selectedPairId = r.selectedCandidatePairId;
    } else if (r.type === 'candidate-pair') {
      const rank = pairRank(r);
      if (rank > bestRank) {
        bestRank = rank;
        bestPair = r;
      }
    } else if (r.type === 'local-candidate') {
      local.add(`${r.candidateType || '?'}/${r.protocol || '?'}`);
    } else if (r.type === 'remote-candidate') {
      remote.add(`${r.candidateType || '?'}/${r.protocol || '?'}`);
    }
  }
  const pair = (selectedPairId && stats.get?.(selectedPairId)) || bestPair;
  let pairStr = 'none';
  if (pair) {
    const lc = pair.localCandidateId ? stats.get?.(pair.localCandidateId) : null;
    const rc = pair.remoteCandidateId ? stats.get?.(pair.remoteCandidateId) : null;
    const proto = lc?.protocol || rc?.protocol || '?';
    pairStr = `${pair.state || 'unknown'}(${lc?.candidateType || '?'}->${rc?.candidateType || '?'},${proto})`;
  }
  return [
    `rxBytes=${rxBytes}`,
    `decFrames=${decFrames}`,
    `pair=${pairStr}`,
    `local=${local.size ? [...local].join('+') : 'none'}`,
    `remote=${remote.size ? [...remote].join('+') : 'none'}`,
  ].join(', ');
}

export async function readInboundVideoDiag(pc, onStats) {
  try {
    const stats = await pc.getStats();
    onStats?.(stats, pc);
    for (const report of stats.values()) {
      if (report.type === 'inbound-rtp' && (report.kind === 'video' || report.mediaType === 'video')) {
        const codec = report.codecId ? stats.get?.(report.codecId)?.mimeType || '' : '';
        return {
          framesDecoded: typeof report.framesDecoded === 'number' ? report.framesDecoded : null,
          framesReceived: Number(report.framesReceived || 0),
          packetsReceived: Number(report.packetsReceived || 0),
          packetsLost: Number(report.packetsLost || 0),
          codec,
        };
      }
    }
  } catch {}
  return null;
}
