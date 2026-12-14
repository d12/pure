// The less common half of framework/ui.js, in two modules that ui.js loads the first time a page needs one (an element
// that uses its features, or an effect ui.js does not do itself), so a page that needs neither downloads only ui.js.
// This one: drawing surfaces, keys, modal dialogs, files (picked or dropped), downloads and the clipboard; uploads and
// WebSockets are in ui-net.js, imported from here on the first such effect.  ui-y.js: drags, scroll reports, motion,
// the offline worker.  attach gets the hooks object to fill (framework/ui.js, H), the root and send.
export function attach(H, root, send) {
  // Files the user picked or dropped stay here; the module gets "id TAB name TAB size TAB type TAB preview" lines
  // (ui.files) and names a file by its id in an upload effect.  A preview URL is made only for raster images: shown
  // by an <img>, such a blob runs nothing (framework/html.pure lets blob: through in src only).
  const files = new Map(); let nfile = 0, net;
  const clean = s => (s + "").split("\t").join(" ").split("\n").join(" ").split("\r").join(" ");
  const lines = list => [...list].map(f => { const id = "f" + ++nfile; files.set(id, f);
    return [id, clean(f.name), f.size, clean(f.type), ["png", "jpeg", "gif", "webp", "avif"].some(t => f.type == "image/" + t) ? URL.createObjectURL(f) : ""].join("\t"); }).join("\n");
  const save = (name, blob) => { const a = document.createElement("a"), u = URL.createObjectURL(blob); a.href = u; a.download = name; document.body.append(a); a.click(); a.remove(); setTimeout(() => URL.revokeObjectURL(u), 1000); };
  const on = (n, f, o) => root.addEventListener(n, f, o), arg = t => t.dataset.arg || "";
  H.lines = lines;
  H.fx["*"] = f => { // every effect ui.js and ui-y.js do not do
    const [k, a, b] = f;
    switch (k) {
      case "download": save(a, new Blob([f[3]], { type: b })); break; // a file the app made, offered as a download
      case "png": { // an SVG document the app made, drawn at scale (percent) on a canvas over a background ("" none), downloaded as PNG
        const img = new Image(), u = URL.createObjectURL(new Blob([b], { type: "image/svg+xml" }));
        img.onload = () => { const c = document.createElement("canvas"), s = (+f[3] || 100) / 100; c.width = Math.max(1, Math.round(img.width * s)); c.height = Math.max(1, Math.round(img.height * s));
          const g = c.getContext("2d"); if (f[4]) { g.fillStyle = f[4]; g.fillRect(0, 0, c.width, c.height); } g.drawImage(img, 0, 0, c.width, c.height); URL.revokeObjectURL(u);
          c.toBlob(b => b && save(a, b), "image/png"); };
        img.onerror = () => URL.revokeObjectURL(u); img.src = u; break;
      }
      case "copy": navigator.clipboard?.writeText(a).catch(() => {}); break; // text to the clipboard
      case "read": { const file = files.get(b); if (file) file.text().then(t => send(a, 200, t), () => send(a, 0, "")); else send(a, 0, ""); break; } // a held file's text, as event TAG
      case "dataurl": { // a held raster image as a data URL, as event TAG with arg "WIDTH HEIGHT"; scaled down to fit f[3] px (0: as it is)
        const file = files.get(b), no = () => send(a, 0, ""); if (!file || !["png", "jpeg", "gif", "webp"].some(t => file.type == "image/" + t)) { no(); break; }
        const img = new Image(), u = URL.createObjectURL(file);
        img.onload = () => { URL.revokeObjectURL(u); const w = img.naturalWidth, h = img.naturalHeight, k = +f[3] && Math.max(w, h) > +f[3] ? +f[3] / Math.max(w, h) : 1;
          if (k == 1 && file.type != "image/gif") { const r = new FileReader(); r.onload = () => send(a, w + " " + h, r.result); r.onerror = no; r.readAsDataURL(file); return; }
          const c = document.createElement("canvas"); c.width = Math.max(1, Math.round(w * k)); c.height = Math.max(1, Math.round(h * k));
          c.getContext("2d").drawImage(img, 0, 0, c.width, c.height); send(a, c.width + " " + c.height, c.toDataURL(file.type == "image/jpeg" ? "image/jpeg" : "image/png", .92)); };
        img.onerror = () => { URL.revokeObjectURL(u); no(); }; img.src = u; break;
      }
      default: (net ||= import("./ui-net.js").then(m => m.net(send, files))).then(n => n(f)); // uploads and sockets: ui-net.js
    }
  };
  // Modal dialogs (view.modal): one that appears is opened with showModal(), so focus moves in and stays in and the
  // page behind it is inert; Escape or a click on the backdrop closes it natively and sends its data-cancel event (the
  // app then stops rendering it; one still rendered is opened again: the model decides).  When it leaves, focus goes
  // back to where it was when the dialog opened.
  const openers = new Map();
  H.after.push(() => {
    for (const [d, o] of openers) if (!d.isConnected || !d.open) { openers.delete(d); if (!d.isConnected && o?.isConnected) o.focus(); }
    for (const d of root.querySelectorAll("dialog[data-modal]")) if (!d.open) { openers.set(d, document.activeElement); try { d.showModal(); } catch {} }
  });
  on("close", e => { const d = e.target; if (d.tagName == "DIALOG" && d.isConnected && d.dataset.cancel) send(d.dataset.cancel, arg(d), ""); }, true);
  on("click", e => { const d = e.target; if (d.tagName != "DIALOG" || !d.open || !d.dataset.cancel) return;
    const r = d.getBoundingClientRect(); if (e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom) d.close(); });
  // data-keydown=KIND data-keys="Escape ArrowDown ctrl+s": those keys, pressed on the element or inside it, are sent
  // as KIND with the key as value, and the browser's own action for them is prevented.  The nearest such element wins.
  // An element with data-keydown and data-global gets its keys wherever focus is, except in a field (an input, a
  // select, a text area, an editable element) and except where a nearer data-keydown took the key: the shortcuts of a
  // drawing surface or an editor, which work after a click on one of its buttons too.
  const press = (t, e, k) => (t.dataset.keys || "").split(" ").includes(k) && (e.preventDefault(), send(t.dataset.keydown, arg(t), k), 1);
  const mods = (e, c, m) => c + (e.altKey ? "alt+" : "") + m + (e.shiftKey && e.key.length > 1 ? "shift+" : "") + e.key;
  addEventListener("keydown", e => {
    const f = e.target;
    if (e.isComposing || !e.key || e.defaultPrevented || f && (f.isContentEditable || ["INPUT", "TEXTAREA", "SELECT"].includes(f.tagName))) return;
    const k = mods(e, e.ctrlKey || e.metaKey ? "ctrl+" : "", "");
    for (const t of root.querySelectorAll("[data-keydown][data-global]")) if (press(t, e, k)) return;
  });
  on("keydown", e => {
    if (e.isComposing || !e.key) return;
    const k = mods(e, e.ctrlKey ? "ctrl+" : "", e.metaKey ? "meta+" : "");
    for (let t = e.target; t?.nodeType == 1; t = t == root ? null : t.parentNode) if (t.dataset.keydown && press(t, e, k)) return;
  });
  // data-drop=KIND: files dropped on the element are sent as event KIND, as a file input's are
  const zone = e => { const t = e.target.closest?.("[data-drop]"); return t && root.contains(t) && t; };
  on("dragover", e => { if (zone(e) && e.dataTransfer?.types.includes("Files")) { e.preventDefault(); e.dataTransfer.dropEffect = "copy"; } });
  on("drop", e => { const t = zone(e); if (t && e.dataTransfer?.files.length) { e.preventDefault(); send(t.dataset.drop, arg(t), lines(e.dataTransfer.files)); } });
  // data-pointer=KIND: a drawing surface.  Pointer input on it is sent as event KIND with arg = what happened and value =
  // where, in CSS px from the element's top left corner, rounded: "down" and "up" with "x y button mods", "move" with
  // "x y buttons mods" (with or without a button held: hover too), "dbl" (a double click) with "x y 0 mods", "wheel"
  // with "x y dx dy mods" (dx dy in px), "leave" when the pointer leaves it, and "size" with "width height" when it
  // appears and whenever its size changes.  mods: 1 shift, 2 alt, 4 ctrl or meta.  Moves and wheels are sent at most
  // once per frame (the last move; wheels summed), and a move or wheel waiting is sent before a down, up or dbl, so
  // the app sees every press at the place it happened.  After a down the surface keeps the pointer until the up even
  // outside it.  The browser's own panning and zooming on the surface are turned off (touch-action, ctrl+wheel).
  const pm = e => (e.shiftKey ? 1 : 0) | (e.altKey ? 2 : 0) | (e.ctrlKey || e.metaKey ? 4 : 0);
  const pxy = (t, e) => { const r = t.getBoundingClientRect(); return Math.round(e.clientX - r.left) + " " + Math.round(e.clientY - r.top); };
  const surface = e => { for (let t = e.target; t?.nodeType == 1; t = t == root ? null : t.parentNode) if (t.dataset.pointer) return t; };
  // the size: a ResizeObserver reports each new surface once at the start, then on every change
  const seen = new WeakSet(), sizes = new ResizeObserver(es => { for (const { target: t } of es) if (t.isConnected) { const r = t.getBoundingClientRect(); send(t.dataset.pointer, "size", Math.round(t.clientWidth || r.width) + " " + Math.round(t.clientHeight || r.height)); } });
  H.after.push(() => { for (const t of root.querySelectorAll("[data-pointer]")) if (!seen.has(t)) { seen.add(t); sizes.observe(t); } });
  const ps = (t, a, v) => t.isConnected && send(t.dataset.pointer, a, v);
  let pmove, pwheel, pframe, pheld;
  const flush = () => { cancelAnimationFrame(pframe); pframe = 0;
    if (pmove) { const m = pmove; pmove = null; ps(m.t, "move", m.v); }
    if (pwheel) { const w = pwheel; pwheel = null; ps(w.t, "wheel", w.xy + " " + Math.round(w.dx) + " " + Math.round(w.dy) + " " + w.m); } };
  const later = () => pframe ||= requestAnimationFrame(flush);
  const press2 = (t, e, a, b) => { flush(); send(t.dataset.pointer, a, pxy(t, e) + " " + b + " " + pm(e)); };
  on("pointerdown", e => { const t = surface(e); if (!t) return; pheld = t;
    try { t.setPointerCapture(e.pointerId); } catch {}
    press2(t, e, "down", e.button); });
  on("pointermove", e => { const t = pheld || surface(e); if (t) { pmove = { t, v: pxy(t, e) + " " + e.buttons + " " + pm(e) }; later(); } });
  on("pointerup", e => { const t = pheld || surface(e); pheld = null; if (t) press2(t, e, "up", e.button); });
  on("pointercancel", e => { const t = pheld; pheld = null; if (t) { flush(); send(t.dataset.pointer, "up", pxy(t, e) + " 0 0"); } });
  on("pointerout", e => { const t = surface(e); if (t && !pheld && !t.contains(e.relatedTarget)) { flush(); send(t.dataset.pointer, "leave", ""); } });
  on("contextmenu", e => { if (surface(e)) e.preventDefault(); }); // a right click on a drawing surface is the app's (a "down" with button 2)
  on("dblclick", e => { const t = surface(e); if (t) press2(t, e, "dbl", 0); });
  on("wheel", e => { const t = surface(e); if (!t) return; e.preventDefault();
    const k = [1, 16, 400][e.deltaMode] || 1;
    if (pwheel?.t != t) pwheel = { t, dx: 0, dy: 0 }; pwheel.xy = pxy(t, e); pwheel.m = pm(e); pwheel.dx += e.deltaX * k; pwheel.dy += e.deltaY * k; later(); }, { passive: false });
}
