// Immersive Viewer signature: the X-ray lens, frame by frame from the class recording. On arrival the lens opens
// through the facade at the issue's pin (drawn over a still of the same shot); scrolling then plays the recorded
// flight through the lens. Listens to 'stage:progress' and 'stage:pause' from site.js.
(() => {
  const stage = document.querySelector('.stage[data-signature="lens"]');
  if (!stage) return;
  const canvas = stage.querySelector('canvas.sig');
  const ctx = canvas && canvas.getContext ? canvas.getContext('2d', { alpha: false }) : null;
  if (!ctx) { stage.classList.add('no-sig'); return; }
  const still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  const base = (stage.dataset.src || 'media/') + 'lens/';
  const steps = (stage.dataset.steps || '').split(',').map(Number).filter((x) => x > 0);
  const pad = (n) => String(n).padStart(3, '0');
  const clamp = (x) => Math.min(1, Math.max(0, x));
  const ease = (x) => 1 - Math.pow(1 - clamp(x), 3);
  const smooth = (a, b, x) => { const t = clamp((x - a) / (b - a)); return t * t * (3 - 2 * t); };
  const frames = [];
  let meta = null, closed = null;
  const state = { p: stage.stageProgress || 0, f: 0, open: still ? 1 : 0, wait: 0.25, visible: true, paused: still, clock: 0, ready: false, shown: -1 };

  const load = (src) => new Promise((ok, no) => { const im = new Image(); im.decoding = 'async'; im.onload = () => ok(im); im.onerror = no; im.src = src; });
  fetch(base + 'lens.json').then((r) => r.json()).then((m) => {
    meta = m;
    return Promise.all([load(base + 'closed.webp'), load(base + 'f000.webp')]);
  }).then(([c, f0]) => {
    closed = c; frames[0] = f0; state.ready = true;
    stage.classList.add('sig-ready');
    buildReadout(); kick();
    // the rest coarse first, then filled in, so any scroll position soon has a frame near it
    const seen = new Set([0]), order = [];
    for (const s of [16, 8, 4, 2, 1]) for (let i = 0; i < meta.count; i += s) if (!seen.has(i)) { seen.add(i); order.push(i); }
    let next = 0;
    const pump = () => { if (next >= order.length) return; const i = order[next++]; load(base + 'f' + pad(i) + '.webp').then((im) => { frames[i] = im; kick(); }, () => {}).then(pump); };
    const start = () => { for (let k = 0; k < 4; k++) pump(); };   // after the page itself has loaded
    if (document.readyState === 'complete') start(); else addEventListener('load', start, { once: true });
  }).catch(() => stage.classList.add('no-sig'));

  const near = (i) => { for (let d = 0; d < meta.count; d++) { if (frames[i - d]) return frames[i - d]; if (frames[i + d]) return frames[i + d]; } return frames[0]; };

  // a quiet readout: this is the recording, not a render made for the page
  let readout = null;
  function buildReadout() {
    readout = document.createElement('p');
    readout.className = 'sig-readout';
    readout.setAttribute('aria-hidden', 'true');
    const a = document.createElement('span'); a.textContent = 'Recorded in Unreal Engine';
    const b = document.createElement('span'); b.className = 'sig-frame';
    readout.append(a, b);
    stage.querySelector('.stage-sticky').appendChild(readout);
  }

  function target(dt) {
    const n = meta.count - 1;
    if (still) { const k = steps.filter((t) => state.p >= t).length; return (meta.stills || [0, Math.round(n * 0.66), n])[k]; }
    const q = clamp((state.p - 0.04) / 0.84);
    if (!state.paused) state.clock += dt;
    const idle = (meta.idle || 0) * (0.5 - 0.5 * Math.cos(state.clock * 0.55)) * (1 - smooth(0, 0.06, q));
    return q * n + idle;
  }

  function draw(w, h, dpr) {
    const W = meta.w, H = meta.h, s = Math.max(w / W, h / H);
    const fx = w / h < 1.2 ? meta.focus : 0;              // portrait: keep the lens in view; wide: lens right of the title
    const ox = Math.min(0, Math.max(w - W * s, w / 2 - fx * W * s)), oy = (h - H * s) / 2;
    ctx.setTransform(s * dpr, 0, 0, s * dpr, ox * dpr, oy * dpr);
    if (state.open < 1) {
      // the lens grows out of the pin, then keeps widening past the filmed lens (outside it the two shots match)
      const o = state.open, g = o < 0.62 ? ease(o / 0.62) : 1 + 2.4 * ease((o - 0.62) / 0.38);
      const [cx, cy, rx, ry, rot] = meta.lens, [sx, sy] = meta.seed, k = Math.min(1, g);
      const ex = sx + (cx - sx) * k, ey = sy + (cy - sy) * k;
      ctx.drawImage(closed, 0, 0, W, H);
      ctx.save();
      ctx.beginPath(); ctx.ellipse(ex, ey, Math.max(0.1, rx * g), Math.max(0.1, ry * g), rot, 0, Math.PI * 2); ctx.clip();
      ctx.drawImage(frames[0], 0, 0, W, H);
      ctx.restore();
      const ring = 1 - smooth(0.5, 0.78, o);
      if (ring > 0) {
        ctx.beginPath(); ctx.ellipse(ex, ey, Math.max(0.1, rx * g), Math.max(0.1, ry * g), rot, 0, Math.PI * 2);
        ctx.strokeStyle = `rgba(255,255,0,${0.22 * ring})`; ctx.lineWidth = 12 / s; ctx.stroke();
        ctx.strokeStyle = `rgba(255,255,0,${0.95 * ring})`; ctx.lineWidth = 2 / s; ctx.stroke();
      }
    } else {
      const i = Math.floor(state.f), a = state.f - i;
      ctx.drawImage(near(i), 0, 0, W, H);
      if (a > 0.02 && frames[i + 1]) { ctx.globalAlpha = a; ctx.drawImage(frames[i + 1], 0, 0, W, H); ctx.globalAlpha = 1; }
    }
    const shown = state.open < 1 ? 0 : Math.round(state.f);
    if (readout && shown !== state.shown) { state.shown = shown; readout.lastChild.textContent = `Frame ${pad(shown + 1)} / ${pad(meta.count)}`; }
  }

  let last = performance.now(), raf = 0;
  function frame(now) {
    raf = 0;
    const dt = Math.min(0.05, (now - last) / 1000); last = now;
    const w = canvas.clientWidth, h = canvas.clientHeight, dpr = Math.min(2, devicePixelRatio || 1);
    if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) { canvas.width = Math.round(w * dpr); canvas.height = Math.round(h * dpr); }
    if (!state.ready) return;
    if (state.open < 1) {
      if (state.paused) state.open = 1;
      else if (state.wait > 0) state.wait -= dt;
      else state.open = Math.min(1, state.open + dt / (state.p > 0.02 ? 0.5 : 2.4));
    }
    const t = target(dt);
    state.f = still ? t : state.f + (t - state.f) * (1 - Math.exp(-dt * 9));
    if (Math.abs(t - state.f) < 0.004) state.f = t;
    draw(w, h, dpr);
    const idling = !still && !state.paused && (meta.idle || 0) > 0 && state.p < 0.1;
    if (state.visible && (state.open < 1 || state.f !== t || idling)) raf = requestAnimationFrame(frame);
  }
  function loop() { if (!raf) { last = performance.now(); raf = requestAnimationFrame(frame); } }
  function kick() { if (state.visible) loop(); }
  stage.addEventListener('stage:progress', (e) => { state.p = e.detail; kick(); });
  stage.addEventListener('stage:pause', (e) => { state.paused = e.detail; kick(); });
  addEventListener('resize', kick);
  if ('IntersectionObserver' in window) new IntersectionObserver((es) => { state.visible = es[0].isIntersecting; if (state.visible) loop(); }).observe(stage);
})();
