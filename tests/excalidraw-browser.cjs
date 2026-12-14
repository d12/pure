// apps/excalidraw end to end in Chromium against its real server (`pure serve --db --push`, framework/live.pure): the
// tools, undo, resize, the style panel, export (PNG, SVG, .excalidraw), opening a saved file, the drawing kept in the
// browser across a reload, and a live room shared by two pages (drawings, moves and pointers both ways, the room
// reloaded from the server's database).
// Usage: node tests/excalidraw-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-draw-")), files = path.join(dir, "ui"), db = path.join(dir, "db");
execFileSync("sh", ["apps/excalidraw/build.sh", files], { stdio: ["ignore", "ignore", "inherit"] });
const L = execFileSync("sh", ["apps/excalidraw/build.sh", "--files"]).toString().trim().split(" ");
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const sleep = ms => new Promise(r => setTimeout(r, ms));
let srv = null, failed = 0;
const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  srv = spawn("build/pure", ["serve", ...L, "xv.main", "--frame", "live.framer", "--trap", "live.trap", "--push", "xv.push", "--db", db, "--port", String(port), "--files", "ui=" + files], { stdio: ["ignore", "ignore", "inherit"] });
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 200) throw e; await sleep(25); } }
  const browser = await chromium.launch(), errors = [];
  const ctx = await browser.newContext({ viewport: { width: 1200, height: 760 }, acceptDownloads: true }), p = await ctx.newPage();
  const watch = q => { q.on("pageerror", e => errors.push(String(e))); q.on("console", m => { if (m.type() === "error") errors.push(m.text()); }); };
  watch(p);
  const drag = async (q, x1, y1, x2, y2, steps = 8) => { await q.mouse.move(x1, y1); await q.mouse.down(); for (let i = 1; i <= steps; i++) { await q.mouse.move(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps); await sleep(16); } await q.mouse.up(); await sleep(40); };
  const count = q => q.evaluate(() => document.querySelectorAll("#xd-els > g").length);
  const until = (q, n) => q.waitForFunction(n => document.querySelectorAll("#xd-els > g").length === n, n, { timeout: 5000 });
  await p.goto(url); await p.waitForFunction(() => window.pure);
  check("the server-rendered page shows the canvas and the welcome", await p.isVisible("#xd-canvas") && await p.isVisible(".xd-welcome"), null);
  await p.keyboard.press("r"); await drag(p, 300, 200, 460, 320); await p.keyboard.press("Escape");
  await p.keyboard.press("o"); await drag(p, 520, 200, 680, 330); await p.keyboard.press("Escape");
  await p.keyboard.press("a"); await drag(p, 465, 260, 515, 262); await p.keyboard.press("Escape");
  await p.keyboard.press("t"); await p.mouse.click(320, 420); await p.waitForSelector("#xd-text"); await p.keyboard.type("Hello"); await p.keyboard.press("Escape");
  await until(p, 4);
  check("rectangle, ellipse, arrow and text drawn", await count(p) === 4 && (await p.textContent("#xd-els text")) === "Hello", await count(p));
  check("the welcome goes once something is drawn", !(await p.isVisible(".xd-welcome")), null);
  await p.keyboard.press("Control+z"); await until(p, 3);
  check("undo takes the text away", await count(p) === 3, await count(p));
  await p.keyboard.press("Control+Shift+Z"); await until(p, 4);
  check("redo brings it back", await count(p) === 4, await count(p));
  await p.mouse.click(300, 260); await sleep(50);
  check("a click on a shape's edge selects it, with handles", await p.locator(".handle:not(.rot)").count() === 4, await p.locator(".handle").count());
  await p.click("button[data-arg='bg:#ffc9c9']"); await sleep(50);
  check("a swatch fills the selected shape (hachure pattern)", await p.locator("#xd-els pattern path[stroke='#ffc9c9']").count() === 1, null);
  const w0 = await p.evaluate(() => document.querySelector("#xd-els > g").getBoundingClientRect().width);
  const h = await p.locator(".handle").nth(2).boundingBox(); await drag(p, h.x + h.width / 2, h.y + h.height / 2, h.x + 80, h.y + 40);
  const w1 = await p.evaluate(() => document.querySelector("#xd-els > g").getBoundingClientRect().width);
  check("dragging a corner handle resizes", w1 > w0 + 50, [w0, w1]);
  await p.keyboard.press("Delete"); await until(p, 3);
  check("Delete removes the selection", await count(p) === 3, await count(p));
  await p.keyboard.press("Control+z"); await until(p, 4);
  await p.reload(); await p.waitForFunction(() => window.pure); await until(p, 4);
  check("the drawing is kept in the browser across a reload", await count(p) === 4, await count(p));
  await p.keyboard.press("Control+e"); await p.waitForSelector("dialog[open] .xd-preview");
  check("export shows a preview of the drawing", await p.locator("dialog[open] .xd-preview g").count() >= 4, null);
  const [png] = await Promise.all([p.waitForEvent("download"), p.click("dialog[open] button[data-arg='png']")]);
  const pngBytes = fs.readFileSync(await png.path());
  check("PNG export downloads a PNG", png.suggestedFilename() === "drawing.png" && pngBytes.slice(1, 4).toString() === "PNG" && pngBytes.length > 2000, [png.suggestedFilename(), pngBytes.length]);
  const [svg] = await Promise.all([p.waitForEvent("download"), p.click("dialog[open] button[data-arg='svg']")]);
  const svgText = fs.readFileSync(await svg.path(), "utf8");
  check("SVG export is a standalone SVG document", svgText.startsWith("<svg xmlns=\"http://www.w3.org/2000/svg\"") && svgText.includes("patternUnits="), svgText.slice(0, 80));
  const [file] = await Promise.all([p.waitForEvent("download"), p.click("dialog[open] button[data-arg='save']")]);
  const saved = fs.readFileSync(await file.path(), "utf8"), doc = JSON.parse(saved);
  check(".excalidraw save is Excalidraw's JSON", doc.type === "excalidraw" && doc.elements.length === 4 && doc.elements.some(e => e.type === "ellipse") && doc.elements.some(e => e.type === "arrow" && e.points.length === 2), saved.slice(0, 120));
  await p.keyboard.press("Escape"); await p.click(".xd-menu-btn"); await p.click("button[data-arg='clear']"); await until(p, 0);
  check("reset the canvas", await count(p) === 0, await count(p));
  const back = path.join(dir, "back.excalidraw"); fs.writeFileSync(back, saved.replace("\"Hello\"", "\"Hello again\""));
  await p.click(".xd-menu-btn"); await p.setInputFiles("input[data-ev='xd.open']", back); await until(p, 4);
  check("opening a .excalidraw file brings the drawing back", await count(p) === 4 && (await p.textContent("#xd-els text")) === "Hello again", await count(p));
  // ---- a live room
  await p.click(".xd-share"); await p.waitForSelector(".xd-share.live", { timeout: 5000 }); await p.keyboard.press("Escape");
  const room = p.url();
  check("Share starts a room at its own URL", /\/r\/[a-z0-9]{12}$/.test(room), room);
  const ctx2 = await browser.newContext({ viewport: { width: 1200, height: 760 } }), q = await ctx2.newPage(); watch(q);
  await q.goto(room); await q.waitForFunction(() => window.pure); await until(q, 4);
  check("a second page opening the link gets the drawing", await count(q) === 4, await count(q));
  await q.keyboard.press("d"); await drag(q, 700, 420, 820, 520); await q.keyboard.press("Escape"); await until(p, 5);
  check("what the second page draws shows on the first", await count(p) === 5, await count(p));
  const x0 = await p.evaluate(() => document.querySelector("#xd-els > g").getBoundingClientRect().x);
  await q.mouse.click(300, 260); await drag(q, 300, 260, 200, 300); await sleep(400);
  const x1 = await p.evaluate(() => document.querySelector("#xd-els > g").getBoundingClientRect().x);
  check("a move on the second page shows on the first", Math.round(x0 - x1) === 100, [x0, x1]);
  await q.mouse.move(900, 150); await sleep(80); await q.mouse.move(910, 160); await sleep(400);
  check("the first page sees the second's pointer and avatar", await p.locator(".peer").count() === 1 && await p.locator(".av").count() === 2, await p.locator(".peer").count());
  await q.reload(); await q.waitForFunction(() => window.pure); await until(q, 5);
  check("the room comes back from the server after a reload", await count(q) === 5, await count(q));
  check("no page errors", errors.length === 0, errors);
  await browser.close();
})().catch(e => { console.error(e); failed++; }).finally(() => { if (srv) srv.kill("SIGKILL"); fs.rmSync(dir, { recursive: true, force: true }); console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0); });
