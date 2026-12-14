// Pure Draw's single-user editing features (apps/excalidraw/README.md) in Chromium, on the front-end-only build
// (`build.sh --static`) served from a plain static file server: element styles, rotation, groups, locks, links,
// lines placed point by point and their point editing, text inside shapes, arrows bound to shapes, align, flip,
// copied styles, the context menu, grid, dark/zen/view modes, the laser, stats, images, the library, find.
//   node tests/excalidraw-editor.cjs
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), http = require("http"), { execFileSync } = require("child_process");
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0;
const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
// the stored scene: one element per line, fields as apps/excalidraw/scene.pure encodes them
const F = "id kind x y w h stroke bg fill sw rough op size seed ver nonce del z text pts ss rnd sa ea font align ang grp lock link sb eb cont frame file".split(" ");
(async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), "draw-editor-")), dir = path.join(root, "draw");
  fs.mkdirSync(dir, { recursive: true }); execFileSync("sh", ["apps/excalidraw/build.sh", "--static", dir], { stdio: ["ignore", "ignore", "inherit"] });
  const types = { ".html": "text/html", ".js": "text/javascript", ".css": "text/css", ".wasm": "application/wasm", ".svg": "image/svg+xml", ".woff2": "font/woff2" };
  const srv = http.createServer((q, r) => { let f = path.join(root, decodeURIComponent(q.url.split("?")[0])); if (f.endsWith("/")) f += "index.html";
    fs.readFile(f, (e, b) => { if (e) { r.writeHead(404); r.end(); return; } r.writeHead(200, { "content-type": types[path.extname(f)] || "application/octet-stream" }); r.end(b); }); });
  await new Promise(r => srv.listen(0, "127.0.0.1", r)); const url = `http://127.0.0.1:${srv.address().port}/draw/`;
  const browser = await chromium.launch(), errors = [];
  const ctx = await browser.newContext({ viewport: { width: 1200, height: 760 } }), p = await ctx.newPage();
  p.on("pageerror", e => errors.push(String(e))); p.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  const drag = async (x1, y1, x2, y2, n = 8) => { await p.mouse.move(x1, y1); await p.mouse.down(); for (let i = 1; i <= n; i++) { await p.mouse.move(x1 + (x2 - x1) * i / n, y1 + (y2 - y1) * i / n); } await p.mouse.up(); await sleep(60); };
  const scene = () => p.evaluate(F => (localStorage.getItem("xd.scene") || "").split("\n").filter(l => l).map(l => Object.fromEntries(l.split("\t").map((v, i) => [F[i], v]))), F);
  const els = async () => (await scene()).filter(e => e.del === "0");
  const count = () => p.evaluate(() => document.querySelectorAll("#xd-els > g").length);
  const until = n => p.waitForFunction(n => document.querySelectorAll("#xd-els > g").length === n, n, { timeout: 5000 });
  const fresh = async () => { await p.evaluate(() => localStorage.clear()); await p.reload(); await p.waitForFunction(() => window.pure); await sleep(50); };
  const key = async k => { await p.keyboard.press(k); await p.evaluate(() => new Promise(r => requestAnimationFrame(() => r()))); };
  await p.goto(url); await p.waitForFunction(() => window.pure, null, { timeout: 15000 }); await fresh();

  // styles of a new rectangle: round edges by default, then dashed, sharp
  await key("r"); await drag(450, 200, 610, 300); await until(1);
  check("new rectangles have round corners", (await p.locator("#xd-els g path").last().getAttribute("d")).includes("Q"), null);
  await p.click("button[data-arg='ss:1']"); await p.click("button[data-arg='rnd:0']"); await sleep(50);
  let r = (await els())[0];
  check("stroke style and edges change the selected shape", r.ss === "1" && r.rnd === "0" && await p.locator("#xd-els path[stroke-dasharray]").count() === 1, r);
  await p.fill("input[data-arg='stroke'][type=color]", "#123456"); await sleep(50);
  check("a custom color from the color picker", (await els())[0].stroke === "#123456", (await els())[0].stroke);
  // rotation by the handle above the shape (shift: 15 degree steps)
  const rot = await p.locator(".handle.rot").boundingBox();
  await p.keyboard.down("Shift"); await drag(rot.x + rot.width / 2, rot.y + rot.height / 2, 670, 250); await p.keyboard.up("Shift");
  r = (await els())[0];
  check("the rotation handle turns the shape (in 15 degree steps with Shift)", +r.ang > 0 && +r.ang % 15 === 0 && (await p.locator(`#xd-els g[data-key='${r.id}']`).getAttribute("transform") || "").startsWith("rotate("), r.ang);
  await key("Control+z"); await sleep(50);
  check("undo turns it back", (await els())[0].ang === "0", (await els())[0].ang);

  // a line placed point by point: click, click, click, Enter; then its points edited
  await key("Escape"); await key("l");
  for (const [x, y] of [[750, 200], [850, 260], [950, 200]]) { await p.mouse.click(x, y); await sleep(40); }
  await p.mouse.move(1010, 300); await sleep(40); await key("Enter"); await until(2);
  let line = (await els()).find(e => e.kind === "4");
  check("a line placed by clicks has its three points", line && line.pts.split(",").length === 6, line && line.pts);
  await p.mouse.dblclick(800, 230); await sleep(60);
  check("double-clicking a line shows its points to edit", await p.locator(".handle.pt").count() === 3, await p.locator(".handle.pt").count());
  await drag(850, 260, 850, 330); line = (await els()).find(e => e.kind === "4");
  check("dragging a point moves it", line.pts.split(",")[3] === "130", line.pts);
  const mid = await p.locator(".handle.mid").first().boundingBox(); await drag(mid.x + mid.width / 2, mid.y + mid.height / 2, 770, 320);
  check("dragging a midpoint adds a point", (await els()).find(e => e.kind === "4").pts.split(",").length === 8, null);
  await key("Escape");

  // arrows: heads, elbows, bound to the shapes they touch
  await fresh(); await key("r"); await drag(450, 200, 570, 300); await key("Escape"); await key("o"); await drag(850, 200, 970, 300); await key("Escape");
  await key("a"); await drag(580, 250, 840, 250); await until(3);
  let arrow = (await els()).find(e => e.kind === "3"), [rect, ell] = (await els()).filter(e => e.kind !== "3");
  check("an arrow drawn between two shapes is bound to both", arrow.sb === rect.id && arrow.eb === ell.id, arrow);
  await p.click("button[data-arg='ea:4']"); await p.click("button[data-arg='atype:2']"); await sleep(50);
  check("arrowheads and the elbow type", (await els()).find(e => e.kind === "3").ea === "4" && (await els()).find(e => e.kind === "3").rnd === "2", null);
  await key("Escape"); await drag(455, 205, 455, 405); arrow = (await els()).find(e => e.kind === "3");
  check("moving a bound shape moves the arrow's end", +arrow.y > 400, arrow.y);
  // text inside a shape: double-click it, type
  await p.mouse.dblclick(910, 250); await p.waitForSelector("#xd-text"); await p.keyboard.type("Hi"); await key("Escape"); await sleep(60);
  const t = (await els()).find(e => e.kind === "6");
  check("double-clicking a shape types text centered inside it", t && t.cont === ell.id && Math.abs(+t.x + +t.w / 2 - 910) <= 2, t);

  // groups, align, flip, lock, copied styles
  await fresh(); await key("r"); await drag(450, 200, 550, 260); await key("Escape"); await key("o"); await drag(650, 330, 770, 420); await key("Escape");
  await key("Control+a"); await key("Control+Shift+ArrowLeft"); let es = await els();
  check("align left lines up the left edges", es[0].x === es[1].x, es.map(e => e.x));
  await key("Control+g"); await key("Escape"); await p.mouse.click(500, 200); await sleep(40);
  check("a click on one element of a group selects the group", await p.locator(".selbox").count() === 2, await p.locator(".selbox").count());
  await key("Control+Shift+G"); await key("Escape");
  await p.mouse.click(500, 200); await key("Shift+H"); es = await els();
  check("flip mirrors the selection", es.length === 2, null);
  await p.click("button[data-arg='stroke:#e03131']"); await key("Control+Alt+c"); await key("Escape");
  await p.mouse.click(510, 331); await key("Control+Alt+v"); es = await els();
  check("copied styles paste onto another shape", es.every(e => e.stroke === "#e03131"), es.map(e => e.stroke));
  await key("Control+Shift+L"); await key("Escape"); await p.mouse.click(510, 331); await sleep(40);
  check("a locked shape is not selected by a click", await p.locator(".selbox").count() === 0, await p.locator(".selbox").count());
  // the context menu
  await p.mouse.click(1150, 600, { button: "right" }); await p.waitForSelector(".xd-ctx");
  check("a right click on the canvas opens the context menu", await p.locator(".xd-ctx >> text=Unlock all").count() === 1, null);
  await p.click(".xd-ctx >> text=Unlock all"); await sleep(50);
  check("unlock all from the context menu", (await els()).every(e => e.lock === "0"), null);
  // a link on the selected element
  await key("Escape"); await p.mouse.click(500, 200); await p.fill("#xd-link", "https://example.com/x"); await sleep(60);
  check("a link on the selected element, with a button to open it", (await els()).some(e => e.link === "https://example.com/x") && await p.locator("a.open[href='https://example.com/x']").count() === 1, null);

  // the page: grid, dark mode (kept), zen and view modes, laser, stats
  await p.mouse.click(1100, 650); await key("Control+'"); await key("Alt+Shift+D");
  check("grid and dark mode", await p.locator("rect.grid").count() === 1 && await p.locator(".xd.dark").count() === 1, null);
  await p.reload(); await p.waitForFunction(() => window.pure); await sleep(100);
  check("grid and dark mode are kept across a reload", await p.locator("rect.grid").count() === 1 && await p.locator(".xd.dark").count() === 1, null);
  await key("Control+'"); await key("Alt+Shift+D");
  await key("Alt+z"); check("zen mode hides the panels", await p.locator(".xd-exit").count() === 1 && await p.locator(".xd-top .right > *").count() === 0, null);
  await key("Alt+z"); await key("Alt+r"); check("view mode hides the tools", await p.locator(".xd-tools").count() === 0, null);
  await key("Escape"); await key("k"); await p.mouse.move(550, 500); await p.mouse.down(); for (let i = 0; i < 6; i++) { await p.mouse.move(550 + i * 30, 500 + i * 5); await sleep(20); }
  check("the laser pointer leaves a trail", await p.locator("path.laser").count() === 1, null);
  await p.mouse.up(); await sleep(1300);
  check("the trail fades", await p.locator("path.laser").count() === 0, null);
  await key("Escape"); await key("Alt+/"); check("stats", await p.locator(".xd-stats >> text=2 elements").count() === 1, await p.locator(".xd-stats").innerText().catch(() => ""));
  await key("Alt+/");

  // frames, find, the library, images
  await fresh(); await key("r"); await drag(500, 250, 600, 330); await key("Escape");
  await key("t"); await p.mouse.click(700, 280); await p.keyboard.type("hello frames"); await key("Escape"); await sleep(60);
  await key("f"); await drag(450, 200, 900, 400); await sleep(60); es = await els();
  const fr = es.find(e => e.kind === "8");
  check("a frame drawn around shapes holds them", fr && es.filter(e => e.frame === fr.id).length === 2, es.map(e => [e.kind, e.frame]));
  await key("Escape"); await p.mouse.click(470, 202); await sleep(40); await drag(470, 202, 520, 232);
  const moved = (await els()).find(e => e.kind === "0");
  check("moving the frame moves what it holds", moved && +moved.x === 550, moved && moved.x);
  await key("Escape"); await key("Control+f"); await p.keyboard.type("frames"); await sleep(80);
  check("find on canvas lists matching texts", await p.locator(".xd-side .results .item").count() === 1, await p.locator(".xd-side .results .item").count());
  await p.click(".xd-side .results .item"); await sleep(60);
  check("a result selects its element", await p.locator(".selbox").count() >= 1, null);
  await key("Escape"); await p.mouse.click(1100, 650); await key("Control+a");
  await p.click(".xd-menu-btn"); await p.click(".xd-menu >> text=Library"); await sleep(40);
  await p.click(".xd-side >> text=Add selected"); await sleep(60);
  check("the selection goes into the library", await p.locator(".lib-item").count() === 1, await p.locator(".lib-item").count());
  const n0 = (await els()).length; await p.click(".lib-use"); await sleep(60);
  check("a library item inserts a copy", (await els()).length === 2 * n0, [n0, (await els()).length]);
  await p.reload(); await p.waitForFunction(() => window.pure); await sleep(100);
  check("the library is kept across a reload", await p.evaluate(() => (localStorage.getItem("xd.lib") || "").length > 0), null);
  const png = Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAFklEQVR4nGP8z8Dwn4GBgYGJAQoAAP//AwMAE/8CBP8FqfEAAAAASUVORK5CYII=", "base64");
  await p.setInputFiles("input[data-ev='xd.image']", { name: "dot.png", mimeType: "image/png", buffer: png }); await sleep(300);
  const img = (await els()).find(e => e.kind === "7");
  check("an inserted image is drawn and its data kept", img && img.file && await p.locator("#xd-els image").count() === 1 && await p.evaluate(id => (localStorage.getItem("xd.files") || "").includes(id), img.file), img);
  await p.reload(); await p.waitForFunction(() => window.pure); await sleep(150);
  check("the image is still drawn after a reload", await p.locator("#xd-els image").count() === 1, await p.locator("#xd-els image").count());

  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.close();
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
