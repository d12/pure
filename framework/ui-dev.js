// Hot reload for framework/ui.js (development only: ui.mount-hot), imported by ui-x.js in hot mode.  It asks for the
// module's ETag; a new one is a rebuild (pure wasm --watch, pure serve --reload --files), OUT.err a failed one.
// A new module replaces the running one and gets the state the old one would have had under the new code, by
// replaying every message the page received, with its time, from init on.  Steps are pure functions of the state, the
// message and now, so the replay is exact and needs no state format shared between the two builds: any change to the
// model's type is fine.  Effects of the replay are dropped (they already happened; their replies are in the log).  If
// the new code traps on a logged message, the old module keeps running.  Problems show over the page, in a box
// outside the app's root that the patcher never touches; shout() with no arguments takes it away.
export function dev(url, load, log, adopt) {
  let box, tag = null, n = 0, looking, failing = "";
  function shout(title, text) {
    box?.remove(); box = null; if (!title) return;
    box = document.createElement("div"); box.id = "pure-dev-error"; box.setAttribute("role", "alert");
    box.style.cssText = "position:fixed;inset:auto 0 0 0;max-height:60vh;overflow:auto;z-index:2147483647;background:#1d1f21;color:#f5f5f5;border-top:4px solid #e5484d;padding:12px 16px;font:13px/1.45 ui-monospace,Menlo,monospace";
    const h = document.createElement("strong"), pre = document.createElement("pre"), x = document.createElement("button");
    h.textContent = title; pre.textContent = text || ""; pre.style.cssText = "margin:8px 0 0;white-space:pre-wrap"; x.textContent = "Dismiss"; x.style.cssText = "float:right"; x.onclick = () => shout();
    box.append(x, h, pre); document.body.appendChild(box);
  }
  async function swap(next) {
    if (log.length > 5000) return location.reload(); // past that, ui.js stopped logging
    const x = await load(next); let out;
    try { for (const [m, t] of log) out = x.step(m, t); }
    catch (e) { console.error("pure: the new module trapped replaying this page's messages; keeping the old one", e);
      return shout("The new module trapped replaying this page's messages; the old one keeps running.", String(e?.stack || e)); }
    shout(); adopt(x, out);
  }
  setInterval(async () => {
    if (looking) return; looking = true;
    try { const r = await fetch(url, { method: "HEAD", cache: "no-store" }), t = r.headers.get("etag") || r.headers.get("last-modified");
      if (r.ok && t) { if (tag !== null && t !== tag) await swap(url + (url.includes("?") ? "&" : "?") + "hot=" + ++n); tag = t; }
      const e = await fetch(url.split("?")[0] + ".err", { cache: "no-store" }), txt = e.ok ? await e.text() : "";
      if (txt !== failing) { failing = txt; if (txt) shout("The last save did not build; the page runs the module before it.", txt); else if (box?.dataset.build) shout(); }
      if (txt && box) box.dataset.build = "1"; }
    catch (e) {} finally { looking = false; }
  }, 300);
  return { trap: (m, e) => shout("The step trapped; the state is unchanged.", "message: " + m.split("\t").join(" | ") + "\n\n" + (e?.stack || e)) };
}
