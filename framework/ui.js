// The DOM side of framework/ui.pure: the only JavaScript a Pure front end ships besides the host (src/wasm-host.js).
// It owns no state and decides nothing.  It turns events on elements with data-ev into messages, applies the view
// the app returns by patching the page in place (so focus, the caret, IME composition and scroll positions survive
// in every node that stays), and performs the effects, whose results come back as messages.  Every byte here is
// paid by every page, so anything only some pages use is in framework/ui-x.js or ui-y.js, imported when a page needs it.
import { load } from "./wasm-host.js";

// out is "N:" and N bytes of markup, then each effect as "K:" and K strings, each "N:" and N bytes (framework/ui.pure,
// ui.out); lengths count bytes, so the split is done on the bytes and multi-byte text cannot shift it
function split(b) {
  const d = new TextDecoder(), fx = []; let p = 0;
  const num = () => { let n = 0; while (p < b.length && b[p] != 58) n = n * 10 + b[p++] - 48; p++; return n; };
  const str = () => { const n = num(); return d.decode(b.subarray(p, p += n)); };
  const view = str();
  while (p < b.length) { const f = []; for (let k = num(); k--;) f.push(str()); fx.push(f); }
  return [view, fx];
}
// The extra modules, each with the elements that make a page load it: ui-x.js has drawing surfaces, keys, dialogs and
// files; ui-y.js drags, scroll reports, motion, preloading links and the offline worker.  A view about to be shown that has such an
// element waits for its module (motion: a node entering must start with its class).
const MODS = [["ui-x", "[data-pointer],[data-keydown],[data-drop],dialog,input[type=file]"], ["ui-y", "[data-drag],[data-scroll],[data-enter],[data-leave],[data-pre]"]];
const FIELDS = ["INPUT", "TEXTAREA", "SELECT"];
// What the extra modules add once loaded (each sets its own): effects by kind ("*": the rest), work after each patch,
// enter/drop (motion: the patcher calls them), lines (files picked)
const H = { fx: {}, after: [] };
const going = new WeakSet(); // nodes leaving with a transition (ui-y.js): the patcher skips them
async function start(root, url, flags, now, hot) {
  let app, busy, shown, typed, dev, swaps = 0; const queue = [], log = [], got = {};
  const hooks = () => H.after.forEach(f => f());
  const need = m => got[m] ||= import("./" + m + ".js").then(x => { x.attach(H, root, send, going, hot, url); H[m] = 1; hooks(); });
  const wants = n => MODS.filter(([m, s]) => !H[m] && n.querySelector(s)).map(([m]) => need(m));
  // shows a view (patching the page) and performs the effects; a promise if it waits for a module first
  const paint = (view, fx) => {
    const t = document.createElement("template"); if (view != shown) t.innerHTML = view;
    const w = wants(t.content), go = () => {
      if (view != shown) kids(root, t.content), shown = view;
      // A server-rendered page was usable before the module ran: keep what was typed meanwhile.  The first view is the
      // server's (its patch changes nothing but the fields), so each field it changed is put back and sent as its change.
      if (typed) for (const [t, v, c] of typed.splice(0)) if (root.contains(t) && (t.type == "file" ? t.files.length : t.value != v || t.checked != c)) {
        if (t.type != "file") t.value = v, t.checked = c; // a file input keeps its files
        field({ type: "change", target: t });
      }
      hooks(); fx.forEach(effect);
    };
    return w.length ? Promise.all(w).then(go) : go();
  };
  // hot reload (ui-dev.js): the module that replayed this page's messages takes over, its last view shown
  const adopt = (x, out) => { app = x; swaps++; if (out) paint(split(out)[0], []); drain(); };
  const send = (kind, arg, value) => { queue.push(kind + "\t" + arg + "\t" + value); drain(); };
  wants(root); if (document.querySelector('meta[name="pure-sw"]')) need("ui-y"); // while the module loads
  if (hot) dev = import("./ui-dev.js").then(m => m.dev(url, load, log, adopt)); // hot reload (development)
  app = await load(url);
  function drain() {
    if (busy || !app) return; busy = 1; // effects that finish while a step runs (or a module is swapped in) wait their turn
    while (queue.length) {
      const m = queue.shift(), t = now ?? Date.now(); let out;
      try { out = app.step(m, t); now = undefined; } catch (e) { console.error("pure: step trapped, state kept", e); if (hot) dev.then(d => d.trap(m, e)); continue; }
      if (hot && log.length <= 5000) log.push([m, t]); // messages to replay into a new module; a trapped one changed nothing
      const p = paint(...split(out));
      if (p) return p.then(() => { busy = 0; drain(); });
    }
    busy = 0;
  }
  const here = () => send("url", 0, location.pathname + location.search);
  function effect(f) {
    const [k, a, b] = f;
    switch (k) {
      case "fetch": { const c = document.querySelector('meta[name="csrf-token"]'); // the page's CSRF token (as Rails pages carry it) goes with every write
        fetch(f[3], b == "GET" || b == "HEAD" ? { method: b } : { method: b, body: f[4], headers: { ...f[5] && { "content-type": f[5] }, ...c && { "x-csrf-token": c.content } } })
        .then(async r => send(a, r.status, await r.text()), () => send(a, 0, "")); break; }
      case "go": history.pushState(null, "", a); scrollTo(0, 0); here(); break; // a new screen starts at its top, as a page load would
      case "replace": history.replaceState(null, "", a); break;
      case "load": location.assign(a); break;
      case "after": setTimeout(() => send(b, 0, ""), +a); break;
      case "focus": root.querySelector(a)?.focus(); break;
      case "title": if (a) document.title = a; break;
      case "store": try { b ? localStorage.setItem(a, b) : localStorage.removeItem(a); } catch {} break;
      case "recall": { let v = ""; try { v = localStorage.getItem(a) || ""; } catch {} send(b, "", v); break; }
      default: need(k == "scroll" ? "ui-y" : "ui-x").then(() => (H.fx[k] || H.fx["*"])(f)); // downloads, uploads, sockets, scroll
    }
  }
  const on = (n, f) => root.addEventListener(n, f), msg = (t, v, k = t.dataset.ev) => send(k, t.dataset.arg || "", v);
  const target = e => { const t = e.target.closest?.("[data-ev]"); return t && root.contains(t) && t; };
  on("click", e => {
    const t = target(e), n = t && t.tagName; if (!t || n == "FORM" || FIELDS.includes(n)) return;
    // a link opened in a new tab or window, or downloaded, is the browser's: only a plain left click is a message
    if (n == "A" && (e.ctrlKey || e.metaKey || e.shiftKey || e.altKey || e.button || t.target == "_blank" || t.hasAttribute("download"))) return;
    e.preventDefault(); msg(t, t.getAttribute("href") || "");
  });
  on("submit", e => { const t = target(e); if (t) { e.preventDefault(); msg(t, new URLSearchParams(new FormData(t)) + ""); } });
  const tick = t => t.type == "checkbox" || t.type == "radio";
  const field = e => {
    const t = target(e); if (!t || !FIELDS.includes(t.tagName)) return;
    if (t.type == "file") { if (e.type != "input") need("ui-x").then(() => msg(t, H.lines(t.files))); return; }
    if (e.type == "input" && (e.isComposing || tick(t) || t.tagName == "SELECT")) return; // IME: wait for compositionend
    msg(t, t.type == "checkbox" ? (t.checked ? "1" : "") : t.value);
  };
  on("input", field);
  on("change", e => { const t = e.target; if (tick(t) || t.type == "file" || t.tagName == "SELECT") field(e); });
  on("compositionstart", e => ime = e.target); // a field mid-composition is left alone by the patcher
  on("compositionend", e => { ime = 0; field({ type: "compositionend", target: e.target }); });
  // data-blur: the event a field sends when focus leaves it (forms show a field's errors from then on)
  on("focusout", e => { const t = e.target; if (t.dataset?.blur) msg(t, t.value, t.dataset.blur); });
  addEventListener("popstate", here);
  // "net": the browser's view of the network, 1 online or 0 offline, at start and on each change (a hint only: a
  // fetch that fails is the real answer, and framework/outbox.pure treats it so)
  const net = () => send("net", navigator.onLine ? "1" : "0", "");
  addEventListener("online", net); addEventListener("offline", net);
  typed = [...root.querySelectorAll("[data-ev]")].filter(t => FIELDS.includes(t.tagName)).map(t => [t, t.value, t.checked]);
  queue.unshift("init\t\t" + flags); net(); // messages sent before the module was there come after init
  send("env", Intl.DateTimeFormat().resolvedOptions().timeZone || "", navigator.languages + "" || navigator.language);
  return { send, get swaps() { return swaps; } };
}

// A page from ui.mount (framework/ui.pure) starts itself: <script type="module" src="ui.js"> is the whole boot.
const mount = document.getElementById("pure-root"), d = mount?.dataset;
if (d?.wasm) start(mount, d.wasm, d.flags || "", d.now ? +d.now : undefined, "hot" in d)
  .then(app => window.pure = app, e => console.error("pure: no module, page as served", e));
// ---- patching: walk old and new children in step, keyed by data-key where given
let ime; // the field an IME is composing in
const key = n => n.nodeType == 1 ? n.getAttribute("data-key") : null;
const same = (a, b) => a.nodeType == b.nodeType && a.nodeName == b.nodeName && key(a) == key(b);
function kids(a, b) {
  const keyed = new Map(); for (let x = a.firstChild; x; x = x.nextSibling) { const k = key(x); if (k != null && !going.has(x)) keyed.set(k, x); }
  const live = n => { while (n && going.has(n)) n = n.nextSibling; return n; }; // a leaving node keeps its place and takes no part
  let x = live(a.firstChild);
  for (let y = b.firstChild; y;) {
    const ny = y.nextSibling, m = keyed.get(key(y));
    if (m && m != x && same(m, y)) { a.insertBefore(m, x); x = m; } // a moved row keeps its node
    if (x && same(x, y)) { patch(x, y); x = live(x.nextSibling); }
    else { a.insertBefore(y, x); H.enter?.(y); }
    y = ny;
  }
  while (x) { const n = live(x.nextSibling); H.drop ? H.drop(a, x) : x.remove(); x = n; }
}
function patch(x, y) {
  if (x.nodeType != 1) { if (x.data != y.data) x.data = y.data; return; }
  const n = x.tagName;
  for (const { name, value } of y.attributes) if (x.getAttribute(name) != value) x.setAttribute(name, value);
  for (const { name } of [...x.attributes]) if (!y.hasAttribute(name) && !(name == "open" && n == "DIALOG")) x.removeAttribute(name); // showModal's open is the shim's
  if (n == "SELECT") kids(x, y); // its options first: the value below picks one of them
  if (FIELDS.includes(n) && x.type != "file") { // a file input's files are the user's: the page cannot set them
    // every keystroke is a step, so the model already holds what the field shows: a difference is the app's own
    // change (clearing a field after a submit) and is applied.  Mid-composition (IME) the field is left alone.
    const v = n == "TEXTAREA" ? y.textContent : n == "SELECT" ? (y.querySelector("option[selected]") || y.querySelector("option"))?.value ?? "" : y.getAttribute("value") || "";
    if (x != ime && x.value != v) x.value = v;
    if (n == "INPUT") x.checked = y.hasAttribute("checked");
  }
  if ("disabled" in x) x.disabled = y.hasAttribute("disabled");
  if (n != "TEXTAREA" && n != "SELECT") kids(x, y);
}
