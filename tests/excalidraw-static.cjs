// The front-end-only Pure Draw (apps/excalidraw/static.pure, `build.sh --static`) in Chromium, served from a plain
// static file server under a subfolder as GitHub Pages serves it: boots with no server, no Share, draws, keeps the
// drawing across a reload, new shapes after a reload get new ids, exports.  With a URL argument it checks that page
// instead (the live site): node tests/excalidraw-static.cjs [URL]
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), http = require("http"), { execFileSync } = require("child_process");
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0;
const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  let url = process.argv[2], srv = null;
  if (!url) {
    const root = fs.mkdtempSync(path.join(os.tmpdir(), "draw-static-")), dir = path.join(root, "pure", "draw");
    fs.mkdirSync(dir, { recursive: true }); execFileSync("sh", ["apps/excalidraw/build.sh", "--static", dir], { stdio: ["ignore", "ignore", "inherit"] });
    const types = { ".html": "text/html", ".js": "text/javascript", ".css": "text/css", ".wasm": "application/wasm", ".svg": "image/svg+xml", ".woff2": "font/woff2" };
    srv = http.createServer((q, r) => { let f = path.join(root, decodeURIComponent(q.url.split("?")[0])); if (f.endsWith("/")) f += "index.html";
      fs.readFile(f, (e, b) => { if (e) { r.writeHead(404); r.end(); return; } r.writeHead(200, { "content-type": types[path.extname(f)] || "application/octet-stream" }); r.end(b); }); });
    await new Promise(r => srv.listen(0, "127.0.0.1", r)); url = `http://127.0.0.1:${srv.address().port}/pure/draw/`;
  }
  const browser = await chromium.launch(), errors = [], bad = [];
  const ctx = await browser.newContext({ viewport: { width: 1200, height: 760 }, acceptDownloads: true }), p = await ctx.newPage();
  p.on("pageerror", e => errors.push(String(e))); p.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  p.on("response", r => { if (r.status() >= 400) bad.push(r.status() + " " + r.url()); });
  const drag = async (x1, y1, x2, y2) => { await p.mouse.move(x1, y1); await p.mouse.down(); for (let i = 1; i <= 8; i++) { await p.mouse.move(x1 + (x2 - x1) * i / 8, y1 + (y2 - y1) * i / 8); await sleep(16); } await p.mouse.up(); await sleep(40); };
  const count = () => p.evaluate(() => document.querySelectorAll("#xd-els > g").length);
  const until = n => p.waitForFunction(n => document.querySelectorAll("#xd-els > g").length === n, n, { timeout: 5000 });
  await p.goto(url); await p.waitForFunction(() => window.pure, null, { timeout: 15000 });
  check("boots from static files: canvas and welcome", await p.isVisible("#xd-canvas") && await p.isVisible(".xd-welcome"), null);
  check("front end only: no Share button", await p.locator(".xd-share").count() === 0, await p.locator(".xd-share").count());
  await p.evaluate(() => localStorage.clear()); await p.reload(); await p.waitForFunction(() => window.pure);
  await p.keyboard.press("r"); await drag(300, 200, 460, 320); await p.keyboard.press("Escape");
  await p.keyboard.press("o"); await drag(520, 200, 680, 330); await p.keyboard.press("Escape");
  await until(2);
  check("draws a rectangle and an ellipse", await count() === 2, await count());
  await p.reload(); await p.waitForFunction(() => window.pure); await until(2);
  check("the drawing is kept across a reload (localStorage)", await count() === 2, await count());
  await p.keyboard.press("d"); await drag(300, 420, 420, 520); await p.keyboard.press("Escape"); await until(3);
  const ids = await p.evaluate(() => [...document.querySelectorAll("#xd-els > g")].map(g => g.getAttribute("data-key")));
  check("a shape drawn after the reload gets a new id", new Set(ids).size === 3, ids);
  await p.click("button[data-arg='menu']"); await p.waitForSelector(".xd-menu");
  check("the menu has Open and Save but no live collaboration", await p.locator(".xd-menu >> text=Save to").count() === 1 && await p.locator(".xd-menu >> text=Live collaboration").count() === 0, null);
  await p.keyboard.press("Escape");
  await p.keyboard.press("Control+e"); await p.waitForSelector("dialog[open] .xd-preview");
  const [svg] = await Promise.all([p.waitForEvent("download"), p.click("dialog[open] button[data-arg='svg']")]);
  check("SVG export downloads", fs.readFileSync(await svg.path(), "utf8").startsWith("<svg"), null);
  const [png] = await Promise.all([p.waitForEvent("download"), p.click("dialog[open] button[data-arg='png']")]);
  check("PNG export downloads", fs.readFileSync(await png.path()).slice(1, 4).toString() === "PNG", null);
  check("the Virgil font loaded", await p.evaluate(() => document.fonts.check("20px Virgil")), null);
  check("no failed requests", bad.length === 0, bad);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); if (srv) srv.close();
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
