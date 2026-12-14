// The DOM side of framework/ui.pure: the only JavaScript a Pure front end ships besides the host (src/wasm-host.js).
// It owns no state and decides nothing.  It turns events on elements with data-ev into messages, applies the view
// the app returns by patching the page in place (so focus, the caret, IME composition and scroll positions survive
// in every node that stays), and performs the effects, whose results come back as messages.
import { load } from "./wasm-host.js";

// out is "N:" and N bytes of markup, then each effect as "K:" and K strings, each "N:" and N bytes (framework/ui.pure,
// ui.out); lengths count bytes, so the split is done on the encoded bytes and multi-byte text cannot shift it
function split(out) {
  const b = new TextEncoder().encode(out), d = new TextDecoder(), fx = []; let p = 0;
  const num = () => { let n = 0; while (p < b.length && b[p] !== 58) n = n * 10 + b[p++] - 48; p++; return n; };
  const str = () => { const n = num(), s = d.decode(b.subarray(p, p + n)); p += n; return s; };
  const view = str();
  while (p < b.length) { const f = []; for (let k = num(); k > 0; k--) f.push(str()); fx.push(f); }
  return [view, fx];
}
const LOG = 5000; // messages kept for hot reload; past that a new module reloads the page instead

// What makes a page load ui-x.js: elements that use its features (and any effect ui.js does not do, hot mode, ui.offline)
const EXTRA = "[data-drag],[data-pointer],[data-keydown],[data-scroll],[data-drop],[data-enter],[data-leave],dialog,input[type=file]";
const EXTRA_IN = ["data-drag=", "data-pointer=", "data-keydown=", "data-scroll=", "data-drop=", "data-enter=", "data-leave=", "<dialog", "type=\"file\""];
let X = null; // ui-x.js once attached: the patcher below calls its enter/drop
const going = new WeakSet(); // nodes leaving with a transition (ui-x.js): the patcher skips them
export async function start(root, url, flags = "", now, hot = false) {
  let app = null, busy = false, shown = null; const queue = [], log = []; // ui-x.js may report sizes before the module is loaded: they wait for init
  let xp = null; const need = () => xp || (xp = import("./ui-x.js").then(m => { X = m.attach({ root, send, going, hot, url, swap }); X.after(); }));
  const shout = (a, b) => { if (hot) need().then(() => X.shout(a, b)); };
  const after = () => { if (X) X.after(); else if (root.querySelector(EXTRA)) need(); };
  if (hot || root.querySelector(EXTRA) || document.querySelector('meta[name="pure-sw"]')) need(); // while the module loads
  app = await load(url);
  function send(kind, arg, value) {
    queue.push(kind + "\t" + arg + "\t" + value); drain();
  }
  function drain() {
    if (busy || !app) return; busy = true; // effects that finish while a step runs (or a module is swapped in) wait their turn
    while (queue.length) {
      let out; const m = queue.shift(), t = now ?? Date.now();
      try { out = app.step(m, t); now = undefined; } catch (e) { console.error("pure: the step trapped; the state is unchanged", e);
        if (hot) shout("The step trapped; the state is unchanged.", "message: " + m.split("\t").join(" | ") + "\n\n" + (e && e.stack || e)); continue; }
      if (hot && log.length <= LOG) log.push([m, t]); // a trapped message changed nothing, so it is not replayed
      const [view, fx] = split(out), show = () => { if (view !== shown) { morph(root, view); shown = view; } after(); for (const f of fx) effect(f); };
      // a view that uses ui-x.js (motion: a node entering must start with its class) waits for it, and the queue with it
      if (!X && EXTRA_IN.some(a => view.includes(a))) { need().then(() => { show(); busy = false; drain(); }); return; }
      show();
    }
    busy = false;
  }
  // Hot reload (development): a new module replaces the running one and gets the state the old one would have had
  // under the new code, by replaying every message the page received, with its time, from init on.  Steps are pure
  // functions of the state, the message and now, so the replay is exact and needs no state format shared between the
  // two builds: any change to the model's type is fine.  Effects of the replay are dropped (they already happened;
  // their replies are in the log).  If the new code traps on a logged message, the old module keeps running.
  let swaps = 0;
  async function swap(next) {
    if (log.length > LOG) { location.reload(); return; }
    const x = await load(next); busy = true; let out;
    try { for (const [m, t] of log) out = x.step(m, t); }
    catch (e) { console.error("pure: the new module trapped replaying this page's messages; keeping the old one", e);
      shout("The new module trapped replaying this page's messages; the old one keeps running.", String(e && e.stack || e)); busy = false; drain(); return; }
    app = x; swaps++; shout(); if (out) { shown = split(out)[0]; morph(root, shown); after(); } busy = false;
    drain();
  }
  function effect(f) {
    switch (f[0]) {
      case "fetch": {
        const [, tag, method, url, body, type] = f, init = { method, credentials: "same-origin", headers: {} };
        if (method !== "GET" && method !== "HEAD") { init.body = body; if (type) init.headers["content-type"] = type; }
        fetch(url, init).then(async r => send(tag, r.status, await r.text()), () => send(tag, 0, ""));
        break;
      }
      case "go": history.pushState(null, "", f[1]); scrollTo(0, 0); send("url", 0, location.pathname + location.search); break; // a new screen starts at its top, as a page load would
      case "replace": history.replaceState(null, "", f[1]); break;
      case "after": setTimeout(() => send(f[2], 0, ""), +f[1]); break;
      case "focus": { const el = root.querySelector(f[1]); if (el) el.focus(); break; }
      case "title": if (f[1]) document.title = f[1]; break;
      case "store": try { if (f[2]) localStorage.setItem(f[1], f[2]); else localStorage.removeItem(f[1]); } catch (e) {} break;
      case "recall": { let v = ""; try { v = localStorage.getItem(f[1]) || ""; } catch (e) {} send(f[2], "", v); break; }
      default: need().then(() => X.effect(f)); // uploads, sockets, scroll: ui-x.js
    }
  }
  const target = e => { const t = e.target.closest && e.target.closest("[data-ev]"); return t && root.contains(t) ? t : null; };
  root.addEventListener("click", e => {
    const t = target(e); if (!t || t.tagName === "FORM" || t.tagName === "INPUT" || t.tagName === "TEXTAREA" || t.tagName === "SELECT") return;
    if (t.tagName === "BUTTON" && t.type === "submit" && t.form && t.form.dataset.ev && !t.dataset.ev) return;
    // a link opened in a new tab or window, or downloaded, is the browser's: only a plain left click is a message
    if (t.tagName === "A" && (e.ctrlKey || e.metaKey || e.shiftKey || e.altKey || e.button !== 0 || t.target === "_blank" || t.hasAttribute("download"))) return;
    e.preventDefault(); send(t.dataset.ev, t.dataset.arg || "", t.getAttribute("href") || "");
  });
  root.addEventListener("submit", e => {
    const t = target(e); if (!t) return; e.preventDefault();
    send(t.dataset.ev, t.dataset.arg || "", new URLSearchParams(new FormData(t)).toString());
  });
  const field = e => {
    const t = target(e); if (!t || !("value" in t) || t.tagName === "BUTTON" || t.tagName === "FORM") return;
    if (t.type === "file") { if (e.type !== "input") need().then(() => send(t.dataset.ev, t.dataset.arg || "", X.lines(t.files))); return; }
    if (e.type === "input" && (e.isComposing || t.type === "checkbox" || t.type === "radio" || t.tagName === "SELECT")) return; // IME: wait for compositionend
    send(t.dataset.ev, t.dataset.arg || "", t.type === "checkbox" ? (t.checked ? "1" : "") : t.value);
  };
  root.addEventListener("input", field);
  root.addEventListener("change", e => { const t = e.target; if (t.type === "checkbox" || t.type === "radio" || t.type === "file" || t.tagName === "SELECT") field(e); });
  root.addEventListener("compositionend", e => field({ type: "compositionend", target: e.target }));
  // data-blur: the event a field sends when focus leaves it (forms show a field's errors from then on)
  root.addEventListener("focusout", e => { const t = e.target; if (t.dataset && t.dataset.blur && root.contains(t)) send(t.dataset.blur, t.dataset.arg || "", t.value); });
  addEventListener("popstate", () => send("url", 0, location.pathname + location.search));
  // "net": the browser's view of the network, 1 online or 0 offline, at start and on each change (a hint only: a
  // fetch that fails is the real answer, and framework/outbox.pure treats it so)
  addEventListener("online", () => send("net", "1", "")); addEventListener("offline", () => send("net", "0", ""));
  // A server-rendered page was usable before the module ran: keep what was typed meanwhile.  The first step shows
  // the server's view again (its patch changes nothing), then each changed field is replayed as its input event.
  const typed = [...root.querySelectorAll("input,textarea,select")].filter(t => t.dataset.ev &&
    (t.type === "file" ? t.files && t.files.length > 0 : t.type === "checkbox" || t.type === "radio" ? t.checked !== t.defaultChecked : t.tagName === "SELECT" ? [...t.options].some(o => o.selected !== o.defaultSelected) : t.value !== t.defaultValue))
    .map(t => [t, t.type === "checkbox" || t.type === "radio" ? t.checked : t.type === "file" ? null : t.value]);
  const early = queue.splice(0); send("init", "", flags); queue.push(...early); send("net", navigator.onLine === false ? "0" : "1", "");
  let tzName = ""; try { tzName = Intl.DateTimeFormat().resolvedOptions().timeZone || ""; } catch (e) {}
  send("env", tzName, (navigator.languages && navigator.languages.length ? navigator.languages : [navigator.language || ""]).join(","));
  for (const [t, v] of typed) if (root.contains(t)) {
    if (typeof v === "boolean") t.checked = v; else if (v !== null) t.value = v; // a file input keeps its files
    field({ type: "change", target: t });
  }
  return { send, swap, get swaps() { return swaps; } };
}

// A page from ui.mount (framework/ui.pure) starts itself: <script type="module" src="ui.js"> is the whole boot.
const mount = typeof document !== "undefined" && document.getElementById("pure-root");
export const ready = mount && mount.dataset.wasm
  ? start(mount, mount.dataset.wasm, mount.dataset.flags || "", mount.dataset.now ? +mount.dataset.now : undefined, "hot" in mount.dataset)
      .then(app => (window.pure = app), e => console.error("pure: the module did not start; the page stays as served", e))
  : null;
// ---- patching: walk old and new children in step, keyed by data-key where given
const composing = new WeakSet();
addEventListener("compositionstart", e => composing.add(e.target), true);
addEventListener("compositionend", e => composing.delete(e.target), true);
export function morph(root, html) {
  const t = document.createElement("template"); t.innerHTML = html; kids(root, t.content);
}
const key = n => n.nodeType === 1 ? n.getAttribute("data-key") : null;
const same = (a, b) => a.nodeType === b.nodeType && a.nodeName === b.nodeName && key(a) === key(b);
function kids(a, b) {
  const keyed = new Map(); for (let x = a.firstChild; x; x = x.nextSibling) { const k = key(x); if (k !== null && !going.has(x)) keyed.set(k, x); }
  const live = n => { while (n && going.has(n)) n = n.nextSibling; return n; }; // a leaving node keeps its place and takes no part
  let x = live(a.firstChild);
  for (let y = b.firstChild; y;) {
    const ny = y.nextSibling, k = key(y);
    if (k !== null && keyed.has(k) && keyed.get(k) !== x && same(keyed.get(k), y)) { const m = keyed.get(k); a.insertBefore(m, x); x = m; } // a moved row keeps its node
    if (!x) { a.appendChild(y); if (X) X.enter(y); }
    else if (!same(x, y)) { a.insertBefore(y, x); if (X) X.enter(y); }
    else { patch(x, y); x = live(x.nextSibling); }
    y = ny;
  }
  while (x) { const n = live(x.nextSibling); if (X) X.drop(a, x); else a.removeChild(x); x = n; }
}
function patch(x, y) {
  if (x.nodeType === 3 || x.nodeType === 8) { if (x.data !== y.data) x.data = y.data; return; }
  for (const { name, value } of y.attributes) if (x.getAttribute(name) !== value) x.setAttribute(name, value);
  for (const { name } of [...x.attributes]) if (!y.hasAttribute(name) && !(name === "open" && x.tagName === "DIALOG")) x.removeAttribute(name); // showModal's open is the shim's
  if (x.tagName === "SELECT") kids(x, y); // its options first: the value below picks one of them
  if ((x.tagName === "INPUT" && x.type !== "file") || x.tagName === "TEXTAREA" || x.tagName === "SELECT") { // a file input's files are the user's: the page cannot set them
    // every keystroke is a step, so the model already holds what the field shows: a difference is the app's own
    // change (clearing a field after a submit) and is applied.  Mid-composition (IME) the field is left alone.
    if (!composing.has(x) && "value" in x) { const v = x.tagName === "TEXTAREA" ? y.textContent : x.tagName === "SELECT" ? ((y.querySelector("option[selected]") || y.querySelector("option") || {}).value ?? "") : y.getAttribute("value") || ""; if (x.value !== v) x.value = v; }
    if (x.type === "checkbox" || x.type === "radio") x.checked = y.hasAttribute("checked");
  }
  if ("disabled" in x) x.disabled = y.hasAttribute("disabled");
  if (x.tagName !== "TEXTAREA" && x.tagName !== "SELECT") kids(x, y);
}
