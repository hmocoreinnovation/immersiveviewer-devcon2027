// Progressive enhancement for the class evidence pages. Without it the page is complete and still: native video
// controls, a still hero background, no reveal, no copy buttons. Respects prefers-reduced-motion.
(() => {
  const root = document.documentElement;
  const still = matchMedia('(prefers-reduced-motion: reduce)');
  const onChange = (mq, fn) => (mq.addEventListener ? mq.addEventListener('change', fn) : mq.addListener(fn));
  const safely = (fn) => { try { fn(); } catch (e) { /* one feature failing must not hide the page */ } };
  root.classList.add('js');

  // Background loop: only plays when motion is welcome; a pause control (moving content longer than 5 s needs one).
  safely(() => {
    const loop = document.querySelector('.hero-loop');
    const toggle = document.querySelector('.loop-toggle');
    if (!loop || !toggle) return;
    let userPaused = false;
    const set = (paused) => {
      if (paused) loop.pause(); else loop.play().catch(() => {});
      toggle.setAttribute('aria-pressed', String(paused));
      root.classList.toggle('loop-paused', paused);
    };
    toggle.hidden = false;
    toggle.addEventListener('click', () => { userPaused = !loop.paused; set(userPaused); });
    set(still.matches);
    onChange(still, (e) => set(e.matches || userPaused));
  });

  // The stage: how far the reader is through it, which caption shows, and a pause control for its animation.
  safely(() => {
    const stage = document.querySelector('.stage');
    if (!stage) return;
    const steps = (stage.dataset.steps || '').split(',').map(Number).filter((x) => x > 0);
    const caps = [...stage.querySelectorAll('.stage-captions li')];
    const rail = [...stage.querySelectorAll('.stage-rail i')];
    const copy = stage.querySelector('.stage-copy'), sticky = stage.querySelector('.stage-sticky');
    const capsBox = stage.querySelector('.stage-captions'), ui = stage.querySelector('.stage-ui');
    const dim = document.createElement('div'); dim.className = 'stage-dim'; dim.setAttribute('aria-hidden', 'true'); sticky.appendChild(dim);
    const intro = stage.nextElementSibling;
    let queued = false;
    // progress at which the next section starts to cover the stage (it overlaps the stage's last screens)
    const exitAt = () => { const span = stage.offsetHeight - innerHeight; const o = intro ? -parseFloat(getComputedStyle(intro).marginTop) || 0 : 0; return span > 0 ? Math.min(1, (span - o) / span) : 1; };
    const update = () => {
      queued = false;
      const span = stage.offsetHeight - innerHeight;
      const raw = span > 0 ? Math.min(1, Math.max(0, -stage.getBoundingClientRect().top / span)) : 0;
      // story progress: 0 to 1 over the screens before the film sheet arrives, so the payoff is never covered
      const p = Math.min(1, raw / exitAt());
      stage.stageProgress = p;   // read by the stage scripts; no CSS variable on the parent (it would restyle the whole stage)
      if (raw > 0.01) stage.classList.add('moved');
      if (copy) { copy.style.opacity = String(Math.max(0, 1 - p * 6)); copy.style.transform = still.matches ? '' : `translateY(${(-90 * p).toFixed(1)}px)`; }
      const k = steps.filter((t) => p >= t).length;
      caps.forEach((c, i) => c.classList.toggle('on', i === k && p > 0.12));
      const edges = [0, ...steps, 1];
      rail.forEach((r, i) => r.style.setProperty('--f', String(Math.min(1, Math.max(0, (p - edges[i]) / (edges[i + 1] - edges[i]))).toFixed(3))));
      // the next section slides over the stage: how far it has come up the screen
      const exit = intro ? Math.min(1, Math.max(0, 1 - intro.getBoundingClientRect().top / innerHeight)) : 0;
      sticky.style.transform = still.matches || !exit ? '' : `scale(${(1 - exit * 0.07).toFixed(4)})`;
      dim.style.opacity = Math.min(0.96, exit * 1.25).toFixed(3);
      const fade = String(Math.max(0, 1 - exit * 8));   // captions are gone before the sheet's edge reaches them
      for (const el of [capsBox, ui, stage.querySelector('.sig-readout')]) if (el) el.style.opacity = fade;
      stage.dispatchEvent(new CustomEvent('stage:progress', { detail: p }));
    };
    addEventListener('scroll', () => { if (!queued) { queued = true; requestAnimationFrame(update); } }, { passive: true });
    addEventListener('resize', update);
    addEventListener('load', update);
    update();
    const t = stage.querySelector('.sig-toggle');
    if (t) {
      t.hidden = false;
      const lab = t.querySelector('.lt-label');
      const set = (paused) => { stage.classList.toggle('sig-paused', paused); if (lab) lab.textContent = paused ? 'Play animation' : 'Pause animation'; stage.dispatchEvent(new CustomEvent('stage:pause', { detail: paused })); };
      t.addEventListener('click', () => set(!stage.classList.contains('sig-paused')));
      if (still.matches) set(true);
    }
  });

  // The film: a large play button over the poster; native controls once it plays, however it starts.
  safely(() => {
    const frame = document.querySelector('.film-frame');
    if (!frame) return;
    const video = frame.querySelector('video');
    const play = frame.querySelector('.play');
    const started = () => { video.controls = true; frame.classList.add('playing'); play.hidden = true; };
    video.controls = false;
    play.hidden = false;
    play.addEventListener('click', () => { started(); video.play().catch(() => {}); video.focus(); });
    video.addEventListener('play', started);
  });

  // Copy buttons on the code excerpts; if copying is refused, select the code so the reader can copy it.
  safely(() => {
    for (const btn of document.querySelectorAll('.proof .copy')) {
      btn.hidden = false;
      btn.addEventListener('click', async () => {
        const code = btn.closest('.proof').querySelector('pre code');
        const text = [...code.querySelectorAll('.ln')].map((l) => l.textContent).join('\n');
        try {
          await navigator.clipboard.writeText(text);
          btn.textContent = 'Copied';
        } catch {
          const range = document.createRange(); range.selectNodeContents(code);
          const sel = getSelection(); sel.removeAllRanges(); sel.addRange(range);
          btn.textContent = 'Selected: press Ctrl+C';
        }
        setTimeout(() => { btn.textContent = 'Copy'; }, 1800);
      });
    }
  });

  // Section menu: mark the section being read, and the one just jumped to.
  safely(() => {
    const links = [...document.querySelectorAll('.toc a[href^="#"]')];
    const mark = (id) => links.forEach((a) => (a.hash === '#' + id ? a.setAttribute('aria-current', 'true') : a.removeAttribute('aria-current')));
    links.forEach((a) => a.addEventListener('click', () => mark(a.hash.slice(1))));
    if (!('IntersectionObserver' in window)) return;
    const spy = new IntersectionObserver((entries) => {
      const seen = entries.filter((e) => e.isIntersecting).sort((a, b) => a.boundingClientRect.top - b.boundingClientRect.top);
      if (seen[0]) mark(seen[0].target.id);
    }, { rootMargin: '-56px 0px -66% 0px' });
    links.map((a) => document.getElementById(a.hash.slice(1))).filter(Boolean).forEach((t) => spy.observe(t));
  });

  // Reveal on scroll, once. Without this, or on any failure, everything is visible.
  const items = document.querySelectorAll('.reveal');
  const showAll = () => items.forEach((el) => el.classList.add('in'));
  try {
    if (still.matches || !('IntersectionObserver' in window)) { showAll(); return; }
    const io = new IntersectionObserver((entries) => {
      for (const e of entries) if (e.isIntersecting) { e.target.classList.add('in'); io.unobserve(e.target); }
    }, { rootMargin: '0px 0px -8% 0px', threshold: 0.08 });
    items.forEach((el) => io.observe(el));
    addEventListener('beforeprint', showAll);
  } catch (e) { showAll(); }
})();
