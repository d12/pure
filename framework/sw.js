// framework/sw.js: the service worker behind ui.offline (framework/ui.pure; docs/frontend-wasm.md, "Pages that open
// offline").  Serve it from the site's root (its scope is the folder it is served from).  Every same-origin GET goes
// to the network first; a good answer is kept, so with no network the last copy of the page, its module and the shim
// open instead.  A page that was never seen falls back to the root page.  Writes never touch the cache: they are the
// app's (framework/outbox.pure keeps them), and answers marked no-store (private pages) are never kept.
// framework/ui.js registers it and sends the page's own files to keep at once ({keep: [urls]}), since the first
// load happened before the worker was there.
const CACHE = "pure-pages";
const keepable = r => r.ok && r.type === "basic" && !(r.headers.get("cache-control") || "").includes("no-store");
self.addEventListener("install", () => self.skipWaiting());
self.addEventListener("activate", e => e.waitUntil(self.clients.claim()));
self.addEventListener("message", e => {
  const keep = e.data && e.data.keep;
  if (!Array.isArray(keep)) return;
  e.waitUntil(caches.open(CACHE).then(c => Promise.all(keep.filter(u => typeof u === "string" && new URL(u, self.location).origin === self.location.origin)
    .map(u => fetch(u).then(r => keepable(r) ? c.put(u, r) : null, () => null)))));
});
self.addEventListener("fetch", e => {
  const r = e.request, u = new URL(r.url);
  if (r.method !== "GET" || u.origin !== self.location.origin || r.headers.has("range")) return; // the network's, untouched
  e.respondWith(fetch(r).then(res => { if (keepable(res)) { const copy = res.clone(); e.waitUntil(caches.open(CACHE).then(c => c.put(r, copy))); } return res; },
    () => caches.match(r, { ignoreVary: true }).then(hit => hit || (r.mode === "navigate" ? caches.match(new URL("./", self.location).href) : null)).then(hit => hit || Response.error())));
});
