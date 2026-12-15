// How fast the feed's no-API pages feel on a slow phone network (docs/one-codebase.md, "Loading and preloading").
// Serves examples/app/feed.pure with a seeded database (8 authors with 40 posts each, a viewer following them all),
// throttles Chromium to Chrome DevTools' "Slow 4G" preset (562.5 ms round trip, 1.44 Mbit/s down, 675 kbit/s up) and
// measures, as medians of RUNS loads or clicks:
//   first load   cold cache: first contentful paint, when the island is running (window.pure), the bytes of the
//                page, and the bytes of the screens its visible links preloaded (in the 3 s after it loads)
//   server       the time and uncompressed size of one GET /sync for 9 screens, unthrottled
//   scroll       total time stuck at the bottom of the timeline while scrolling until 6 pages (120 posts) are shown, at 500,
//                1,000 and 2,000 px/s: next page fetched when its link is wholly on screen, or a screen's height ahead
//   navigation   click to the next screen painted (an author's posts; the timeline's next pages are the scroll's):
//                  page load  the same screen as a full server-rendered page load (what the app does without the island)
//                  on click   the island fetches the screen's slice when the link is clicked (no preloading)
//                  hover      the pointer rests on the link HOVER ms before the click, as a person aiming at it does
//                  visible    the link has been on screen for a moment (the island preloads links as they appear)
// Usage: node tests/feed-speed.cjs [RUNS] [HOVER]   (needs playwright and its Chromium; from the repository root, after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const RUNS = +(process.argv[2] || 7), HOVER = +(process.argv[3] || 250);
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-speed-")), files = path.join(dir, "ui"), db = path.join(dir, "db"), key = path.join(dir, "key");
fs.mkdirSync(files); fs.writeFileSync(key, require("crypto").randomBytes(64));
execFileSync("build/pure", ["wasm", "examples/app/client.pure", "-o", path.join(files, "feed.wasm"), "--step", "fc.main", "--gzip"], { stdio: "inherit" });
for (const x of ["ui", "ui-x", "ui-y", "ui-net", "ui-dev", "wasm-host"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(files, x + ".js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}`;
const srv = spawn("build/pure", ["serve", "examples/app/feed.pure", "main", "--frame", "live.framer", "--trap", "live.trap", "--push", "push", "--db", db,
  "--key", "session=" + key, "--files", "ui=" + files, "--port", String(port)], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
const med = xs => { const s = [...xs].sort((a, b) => a - b); return Math.round(s[s.length >> 1]); };
const SLOW4G = { offline: false, latency: 562.5, downloadThroughput: 1.6 * 1024 * 1024 / 8 * 0.9, uploadThroughput: 750 * 1024 / 8 * 0.9 };
const api = async (method, p, body, tok) => {
  const r = await fetch(url + p, { method, body, headers: { ...tok && { authorization: "Bearer " + tok }, ...body && { "content-type": "application/x-www-form-urlencoded" } } });
  return r.status < 300 && r.status != 204 ? r.json() : {};
};
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  // seed: authors a0..a7 with 40 posts each, interleaved in time; the viewer follows all of them (a backfill each)
  const authors = [];
  for (let a = 0; a < 8; a++) authors.push((await api("POST", "/signup", `name=a${a}&email=a${a}%40example.com&password=correct+horse+${a}`)).token);
  const v = await api("POST", "/signup", "name=viewer&email=v%40example.com&password=correct+horse+v");
  for (let a = 0; a < 8; a++) await api("POST", "/follow/a" + a, "", v.token);
  for (let n = 0; n < 40; n++) for (let a = 0; a < 8; a++) await api("POST", "/posts", `body=post+${n}+by+a${a}%2C+about+the+weather+and+the+wall`, authors[a]);
  const browser = await chromium.launch(), out = {};
  // the server's side, unthrottled: one GET /sync for the timeline and the 8 author screens (every read each makes,
  // inbox -> posts -> authors, is answered in the server's process: the browser makes one request however they chain)
  const q = "/sync?s=/," + [0, 1, 2, 3, 4, 5, 6, 7].map(a => "/u/a" + a).join(","), ms = [];
  for (let i = 0; i < 21; i++) { const t = performance.now(); const r = await fetch(url + q, { headers: { authorization: "Bearer " + v.token, "accept-encoding": "br" } }); const b = await r.arrayBuffer(); ms.push(performance.now() - t); out.syncRawBytes = b.byteLength; }
  out.syncMs = Math.round(med(ms.map(x => x * 10))) / 10;
  const ctx = await browser.newContext({ serviceWorkers: "block" });
  await ctx.addInitScript(() => { // sessionStorage.mode: "none" no preloading, "hover" only on hover (links coming into view are not reported), "bottom" links reported only once wholly on screen
    const mode = sessionStorage.mode, IO = window.IntersectionObserver;
    if (mode == "bottom") window.IntersectionObserver = class extends IO { constructor(f) { super(f, { threshold: 1 }); } }; // a link counts once wholly on screen
    else if (mode) window.IntersectionObserver = class { observe() {} unobserve() {} };
    if (mode == "none") for (const n of ["pointerover", "focusin"]) addEventListener(n, e => e.stopPropagation(), true);
  });
  await ctx.addInitScript(() => { let p; Object.defineProperty(window, "pure", { configurable: true, get: () => p, set: x => { p = x; window.readyAt = performance.now(); } }); });
  const page = await ctx.newPage(), cdp = await ctx.newCDPSession(page), errors = [];
  page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url + "/"); const f = page.locator("form[action='/signin']");
  await f.locator("input[name=name]").fill("viewer"); await f.locator("input[name=password]").fill("correct horse v"); await f.locator("button").click();
  await page.waitForFunction(() => window.pure);
  await cdp.send("Network.enable"); await cdp.send("Network.emulateNetworkConditions", SLOW4G);
  // bytes on the wire, and of them the slices of screens fetched ahead (GET /sync?s= for screens other than the first)
  let bytes = 0, ahead = 0; const urls = {};
  cdp.on("Network.requestWillBeSent", e => urls[e.requestId] = e.request.url);
  cdp.on("Network.loadingFinished", e => { bytes += e.encodedDataLength; if (/\/sync\?s=(?!\/$)/.test(urls[e.requestId] || "")) ahead += e.encodedDataLength; });
  // first load, cold
  const fcp = [], ready = [], load = [], pre = [];
  for (let i = 0; i < RUNS; i++) {
    await cdp.send("Network.setCacheDisabled", { cacheDisabled: true }); bytes = ahead = 0;
    await page.goto(url + "/"); await page.waitForFunction(() => window.pure, null, { timeout: 60000 }); await sleep(3000);
    const t = await page.evaluate(() => [performance.getEntriesByName("first-contentful-paint")[0]?.startTime, window.readyAt]);
    fcp.push(t[0]); ready.push(t[1]); load.push(bytes - ahead); pre.push(ahead);
  }
  out.firstLoad = { fcp: med(fcp), interactive: med(ready), bytes: med(load), preloadBytes: med(pre) }; // preloadBytes: the next screens, fetched once the page is idle
  await cdp.send("Network.setCacheDisabled", { cacheDisabled: false });
  const islandNav = await page.evaluate(() => !!document.querySelector("#pure-root a[data-pre]"));
  // click to paint.  The click's time is taken in the page; painted is the first frame after the new screen's marker
  // is in the document (an island screen), or the new page's first contentful paint (a page load).
  const screens = [["author", () => page.locator("ul.feed li a").first(), "h2"]];
  const watch = sel => page.evaluate(sel => new Promise(res => {
    const t0 = performance.now(); window.t0 = t0;
    const seen = () => { if (document.querySelector(sel)) { o.disconnect(); requestAnimationFrame(() => res(performance.now() - t0)); return 1; } };
    const o = new MutationObserver(seen); o.observe(document, { subtree: true, childList: true });
  }), sel);
  const home = async () => { await page.goto(url + "/"); await page.waitForFunction(() => window.pure, null, { timeout: 60000 }); await sleep(200); };
  out.nav = {};
  for (const [name, link, marker] of screens) {
    if (!islandNav) break;
    const r = { pageLoad: [], onClick: [], hover: [], visible: [] };
    for (let i = 0; i < RUNS; i++) {
      // a full page load of the same screen
      await home(); const href = await link().getAttribute("href");
      const t0 = Date.now(); await page.goto(url + href); await page.waitForLoadState("load");
      r.pageLoad.push(await page.evaluate(t0 => performance.timeOrigin + performance.getEntriesByName("first-contentful-paint")[0].startTime - t0, t0));
      // the island without preloading, then with only hover preloading (mode: an init script turns the triggers off)
      await page.evaluate(() => sessionStorage.mode = "none"); await home();
      let w = watch(marker); await link().evaluate(a => a.click()); r.onClick.push(await w);
      await page.evaluate(() => sessionStorage.mode = "hover"); await home();
      await link().hover(); await sleep(HOVER); w = watch(marker); await link().evaluate(a => a.click()); r.hover.push(await w);
      // visible: the link has been on screen for 3 s
      await page.evaluate(() => sessionStorage.mode = ""); await home(); await link().scrollIntoViewIfNeeded(); await sleep(3000);
      w = watch(marker); await link().evaluate(a => a.click()); r.visible.push(await w);
    }
    out.nav[name] = Object.fromEntries(Object.entries(r).map(([k, x]) => [k, med(x)]));
  }
  // infinite scroll: the reader scrolls the timeline at SPEED px/s until 120 rows (6 pages of 20) are on the page.  A stall is the time spent at
  // the bottom with nothing more to show.  "bottom" fetches the next page when its link is wholly on screen (the
  // usual infinite scroll); "ahead" is the island as built, when the link comes within a screen's height.
  if (islandNav) {
    out.scroll = {};
    for (const speed of [500, 1000, 2000]) for (const mode of ["bottom", "ahead"]) {
      const st = [];
      for (let i = 0; i < RUNS; i++) {
        await page.evaluate(m => sessionStorage.mode = m, mode == "ahead" ? "" : mode); await home();
        st.push(await page.evaluate(speed => new Promise(res => {
          let stall = 0, h = document.documentElement.scrollHeight, t = performance.now();
          const end = performance.now() + 60000;
          const tick = () => {
            const now = performance.now(), dt = now - t; t = now;
            const H = document.documentElement.scrollHeight;
            if (H > h) h = H;
            if (document.querySelectorAll("ul.feed li").length >= 120 || now > end) return res(Math.round(stall));
            if (scrollY + innerHeight >= H - 1) stall += dt; else scrollBy(0, speed * dt / 1000);
            requestAnimationFrame(tick);
          };
          requestAnimationFrame(tick);
        }), speed));
      }
      out.scroll[speed + "px/s " + mode] = med(st);
    }
  }
  out.errors = errors;
  console.log(JSON.stringify(out, null, 1));
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
