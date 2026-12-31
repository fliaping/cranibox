// [CraniBox] Renders the host's physical mouse pointer on the viewer when the human
// sitting at the host moves their physical mouse onto a streamed/virtual display
// (extended-display / Sidecar workflow), while auto-hiding the instant the viewer's
// own mouse moves so double cursors never appear.

const SVG_NS = 'http://www.w3.org/2000/svg';

const SHAPES = {
  default: {
    w: 24,
    h: 24,
    hx: 4,
    hy: 3,
    svg: '<path d="M4.5 2.8v17.2l4.3-4.3 2.8 5.8 2.4-1.1-2.8-5.7h5.8L4.5 2.8Z" fill="#111" stroke="#fff" stroke-width="1.6" stroke-linejoin="round"/>',
  },
  pointer: {
    w: 24,
    h: 24,
    hx: 9,
    hy: 3,
    svg: '<path d="M9 3.2v9.1l-1.9-1.8a1.6 1.6 0 0 0-2.3 2.2l4.8 6.4a3 3 0 0 0 2.4 1.2h4.2a3.3 3.3 0 0 0 3.3-3.3v-5.3a1.5 1.5 0 0 0-2.6-1 1.5 1.5 0 0 0-2.5-.6 1.5 1.5 0 0 0-2.4-.5V3.2a1.5 1.5 0 1 0-3 0Z" fill="#fff" stroke="#111" stroke-width="1.5" stroke-linejoin="round"/>',
  },
  text: {
    w: 20,
    h: 24,
    hx: 10,
    hy: 12,
    svg: '<path d="M6.5 4.5h7M6.5 19.5h7M10 4.5v15" fill="none" stroke="#fff" stroke-width="3.6" stroke-linecap="round"/><path d="M6.5 4.5h7M6.5 19.5h7M10 4.5v15" fill="none" stroke="#111" stroke-width="1.6" stroke-linecap="round"/>',
  },
  'ew-resize': {
    w: 24,
    h: 24,
    hx: 12,
    hy: 12,
    svg: '<path d="M3 12l4.5-4v2.6h9V8L21 12l-4.5 4v-2.6h-9V16L3 12Z" fill="#111" stroke="#fff" stroke-width="1.4" stroke-linejoin="round"/>',
  },
  'ns-resize': {
    w: 24,
    h: 24,
    hx: 12,
    hy: 12,
    svg: '<path d="M12 3l4 4.5h-2.6v9H16L12 21l-4-4.5h2.6v-9H8L12 3Z" fill="#111" stroke="#fff" stroke-width="1.4" stroke-linejoin="round"/>',
  },
  crosshair: {
    w: 24,
    h: 24,
    hx: 12,
    hy: 12,
    svg: '<path d="M12 3v18M3 12h18" stroke="#fff" stroke-width="3.4" stroke-linecap="round"/><path d="M12 3v18M3 12h18" stroke="#111" stroke-width="1.5" stroke-linecap="round"/>',
  },
};

function resolveShape(name) {
  if (!name || name === 'default' || name === 'auto') return SHAPES.default;
  if (name === 'text' || name === 'vertical-text') return SHAPES.text;
  if (name === 'pointer' || name === 'grab' || name === 'grabbing' || name === 'alias' || name === 'copy') return SHAPES.pointer;
  if (name === 'ew-resize' || name === 'col-resize' || name === 'e-resize' || name === 'w-resize') return SHAPES['ew-resize'];
  if (name === 'ns-resize' || name === 'row-resize' || name === 'n-resize' || name === 's-resize') return SHAPES['ns-resize'];
  if (name === 'crosshair') return SHAPES.crosshair;
  return SHAPES.default;
}

export function createHostCursorOverlay({ stage, zoom }) {
  const el = document.createElement('div');
  el.id = 'cbHostCursor';
  el.className = 'cb-host-cursor';
  el.hidden = true;
  el.setAttribute('aria-hidden', 'true');

  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', '0 0 24 24');
  el.append(svg);
  stage.append(el);

  let currentShape = SHAPES.default;
  let visible = false;
  let normX = 0;
  let normY = 0;
  let lastViewerMouseAt = 0;

  function applyShape(spec) {
    currentShape = spec;
    svg.setAttribute('viewBox', `0 0 ${spec.w} ${spec.h}`);
    svg.style.width = `${spec.w}px`;
    svg.style.height = `${spec.h}px`;
    svg.innerHTML = spec.svg;
    position();
  }

  function position() {
    if (!visible) return;
    const frame = zoom?.frame;
    if (!frame || frame.width <= 0 || frame.height <= 0) {
      el.hidden = true;
      return;
    }
    const stageRect = stage.getBoundingClientRect();
    const px = frame.left - stageRect.left + normX * frame.width - currentShape.hx;
    const py = frame.top - stageRect.top + normY * frame.height - currentShape.hy;
    el.style.transform = `translate3d(${px.toFixed(1)}px, ${py.toFixed(1)}px, 0)`;
    el.hidden = false;
  }

  function hide() {
    visible = false;
    el.hidden = true;
  }

  // Hide immediately when the viewer user moves their own mouse on the stage
  // so there are never two overlapping cursors.
  stage.addEventListener('pointermove', (e) => {
    if (e.pointerType === 'mouse' || e.pointerType === 'pen') {
      lastViewerMouseAt = performance.now();
      if (visible) hide();
    }
  }, { passive: true });

  window.addEventListener('resize', position, { passive: true });
  applyShape(SHAPES.default);

  return {
    update(msg) {
      if (!msg?.visible) {
        hide();
        return;
      }
      // Brief 180ms grace after viewer mouse move to avoid stale in-flight host frames flashing.
      if (performance.now() - lastViewerMouseAt < 180) return;
      normX = Math.max(0, Math.min(1, Number(msg.x) || 0));
      normY = Math.max(0, Math.min(1, Number(msg.y) || 0));
      visible = true;
      position();
    },
    setShape(shape) {
      applyShape(resolveShape(shape));
    },
    reposition: position,
    hide,
  };
}
