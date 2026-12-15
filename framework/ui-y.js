// The other extra module of framework/ui.js (ui-x.js has the first): drags of keyed rows, scroll reports and the scroll
// effect, enter/leave motion and the offline worker.  attach gets the hooks object to fill (framework/ui.js, H), the
// root, send, the set of leaving nodes the patcher skips, whether the page is in hot mode and the module's URL.
export function attach(H, root, send, going, hot, url) {
  const on = (n, f, o) => root.addEventListener(n, f, o), arg = t => t.dataset.arg || "";
  H.fx.scroll = f => { const el = root.querySelector(f[1]); if (el) el.scrollTop = +f[2]; };
  // data-scroll=KIND: where the element is scrolled to and how tall it is, sent as KIND "top height" once per frame
  // while it scrolls, and whenever its size changes (a ResizeObserver reports each new element once at the start, so
  // the app learns its viewport without asking)
  const frame = new Set(), seen = new WeakSet();
  const where = t => { if (frame.has(t)) return; frame.add(t); requestAnimationFrame(() => { frame.delete(t); if (t.isConnected) send(t.dataset.scroll, arg(t), Math.round(t.scrollTop) + " " + t.clientHeight); }); };
  const sizes = new ResizeObserver(es => { for (const e of es) where(e.target); });
  H.after.push(() => { for (const t of root.querySelectorAll("[data-scroll]")) if (!seen.has(t)) { seen.add(t); sizes.observe(t); } });
  on("scroll", e => { const t = e.target; if (t.dataset?.scroll && root.contains(t)) where(t); }, true);
  // data-pre=KIND on a link: the screen it opens is worth fetching before the click.  KIND is sent with value = the
  // href when a pointer comes over the link or it takes focus (arg "1": a click is likely), and when links come within
  // a screen's height of the view (arg "0", one message for all that appeared together, so the app can ask for them in one request).  The
  // patcher reuses a link's node for another screen's link, so each node is reported again when its href changes.
  const shown = new WeakMap(), aimed = new WeakMap(), href = t => t.getAttribute("href");
  const viz = new IntersectionObserver(es => { const v = es.filter(e => e.isIntersecting).map(e => (viz.unobserve(e.target), e.target)); if (v.length) send(v[0].dataset.pre, "0", v.map(href).join(" ")); }, { rootMargin: "100%" });
  H.after.push(() => { for (const t of root.querySelectorAll("[data-pre]")) if (shown.get(t) != href(t)) { shown.set(t, href(t)); viz.unobserve(t); viz.observe(t); } });
  const aim = e => { const t = e.target.closest?.("[data-pre]"); if (t && root.contains(t) && aimed.get(t) != href(t)) { aimed.set(t, href(t)); send(t.dataset.pre, "1", href(t)); } };
  on("pointerover", aim); on("focusin", aim);
  // data-drag=KIND on a row's handle (the row: the nearest element with data-key): drag the row among its keyed
  // siblings with a mouse, pen or finger.  It follows the pointer (class "dragging"); on release the app gets event
  // KIND with arg = the row's key and value = the index it was dropped at among the others, and decides.  A drag of
  // under 5 px is a click.  The keyboard's way is the app's: data-keys on the handle (view.keys).
  let held;
  const unhold = () => { if (held?.moved) { held.row.classList.remove("dragging"); held.row.style.transform = ""; } held = null; };
  on("pointerdown", e => {
    const h = e.target.closest?.("[data-drag]"), row = h?.closest("[data-key]");
    if (!row || !root.contains(h) || e.button) return;
    held = { row, kind: h.dataset.drag, y0: e.clientY, id: e.pointerId, at: -1 };
    try { h.setPointerCapture(e.pointerId); } catch {}
  });
  on("pointermove", e => {
    if (held?.id !== e.pointerId) return;
    const dy = e.clientY - held.y0, row = held.row; if (!held.moved && Math.abs(dy) < 5) return;
    held.moved = 1; row.classList.add("dragging"); row.style.transform = "translateY(" + dy + "px)";
    held.at = [...row.parentElement.children].filter(n => n != row && n.hasAttribute("data-key") && !going.has(n) && (n = n.getBoundingClientRect()).top + n.height / 2 < e.clientY).length;
    e.preventDefault();
  });
  on("pointerup", e => {
    if (held?.id !== e.pointerId) return;
    const d = held; unhold();
    if (d.moved) { const eat = x => { x.stopPropagation(); x.preventDefault(); }; addEventListener("click", eat, { capture: true, once: true }); setTimeout(() => removeEventListener("click", eat, { capture: true })); send(d.kind, d.row.getAttribute("data-key"), d.at + ""); }
  });
  on("pointercancel", unhold);
  // Motion: data-enter names a class a new node starts with, taken off two frames later so CSS transitions run from
  // it; data-leave names a class put on a removed node, which stays (inert, hidden from screen readers) until its
  // transition or animation has run, then goes.  With prefers-reduced-motion neither happens: nodes come and go at once.
  const still = () => matchMedia("(prefers-reduced-motion: reduce)").matches;
  H.enter = y => { if (y.nodeType == 1 && !still()) for (const n of [y, ...y.querySelectorAll("[data-enter]")]) {
    const c = n.getAttribute("data-enter"); if (c) { n.classList.add(c); requestAnimationFrame(() => requestAnimationFrame(() => n.classList.remove(c))); } } };
  const ms = t => Math.max(0, ...t.split(",").map(v => (parseFloat(v) || 0) * (v.trim().endsWith("ms") ? 1 : 1000)));
  H.drop = (a, x) => {
    const c = x.nodeType == 1 && x.getAttribute("data-leave");
    if (!c || still()) return x.remove();
    going.add(x); x.inert = true; x.setAttribute("aria-hidden", "true"); x.classList.add(c);
    const s = getComputedStyle(x), w = Math.max(ms(s.transitionDuration) + ms(s.transitionDelay), ms(s.animationDuration) + ms(s.animationDelay));
    w ? setTimeout(() => x.remove(), w + 20) : x.remove();
  };
  // ui.offline in the head (<meta name="pure-sw">): register framework/sw.js, which keeps the last copy of the page and
  // its files for when there is no network; not in development (hot reload wants every build fresh)
  const sw = document.querySelector('meta[name="pure-sw"]');
  if (sw && !hot && navigator.serviceWorker)
    navigator.serviceWorker.register(sw.content).then(() => navigator.serviceWorker.ready)
      .then(r => r.active?.postMessage({ keep: [location.pathname + location.search, ...[url, "ui.js", "ui-x.js", "ui-y.js"].map((f, i) => new URL(f, i ? import.meta.url : location.href).href)] }))
      .catch(e => console.warn("pure: no service worker, so no offline copy", e));
}
