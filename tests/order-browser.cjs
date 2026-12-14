// examples/order.pure end to end (data-drag in framework/ui.js): reorder a list with a mouse, a finger and the keyboard.
// Checks a mouse drag of a handle moves the row where it is dropped, a short press is not a drag, a finger does the same
// on a phone, the arrow keys on a handle move its row by one with focus kept, and the status line says where it went.
// Usage: node tests/order-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium, devices } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-order-"));
const L = fs.readFileSync("examples/order.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/order.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "order.wasm"), "--step", "od.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", ...L, "od.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const order = p => p.locator("#od-list li").allTextContents().then(x => x.map(t => t.replace("⠿", "")).join(" "));
const centre = async (p, sel) => { const b = await p.locator(sel).boundingBox(); return [b.x + b.width / 2, b.y + b.height / 2]; };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url); await page.waitForFunction(() => window.pure);
  // mouse: Rent's handle dragged to below Books
  const [x, y] = await centre(page, "#od-h1"), [, yb] = await centre(page, "#od-h4");
  await page.mouse.move(x, y); await page.mouse.down();
  for (let k = 1; k <= 10; k++) await page.mouse.move(x, y + (yb + 10 - y) * k / 10);
  const following = await page.evaluate(() => { const li = document.getElementById("od-h1").closest("li"); return li.classList.contains("dragging") && li.style.transform.startsWith("translateY("); });
  await page.mouse.up(); await sleep(50);
  check("while dragged the row follows the pointer", following, following);
  check("a mouse drag moves the row where it is dropped", await order(page) === "Groceries Climbing Books Rent Holiday", await order(page));
  check("the status line says where it went", await page.textContent("#od-note") === "Rent moved to position 4 of 5.", await page.textContent("#od-note"));
  check("after the drop the row is back in the flow", await page.evaluate(() => { const li = document.getElementById("od-h1").closest("li"); return !li.classList.contains("dragging") && li.style.transform === ""; }), "");
  const [hx, hy] = await centre(page, "#od-h5"); await page.mouse.move(hx, hy); await page.mouse.down(); await page.mouse.move(hx, hy + 2); await page.mouse.up(); await sleep(50);
  check("a short press is not a drag", await order(page) === "Groceries Climbing Books Rent Holiday", await order(page));
  // keyboard: Holiday's handle, ArrowUp twice
  await page.focus("#od-h5"); await page.keyboard.press("ArrowUp"); await sleep(30); await page.keyboard.press("ArrowUp"); await sleep(30);
  check("ArrowUp on a handle moves its row up, one place a press", await order(page) === "Groceries Climbing Holiday Books Rent", await order(page));
  check("focus stays on the handle that moved", await page.evaluate(() => document.activeElement.id) === "od-h5", await page.evaluate(() => document.activeElement.id));
  check("its name says its new place", await page.getAttribute("#od-h5", "aria-label") === "Move Holiday, position 3 of 5", await page.getAttribute("#od-h5", "aria-label"));
  // a finger on a phone: Climbing's handle to the top
  const phone = await browser.newContext({ ...devices["Pixel 7"] }), p2 = await phone.newPage(); p2.on("pageerror", e => errors.push(String(e)));
  await p2.goto(url); await p2.waitForFunction(() => window.pure);
  const [cx, cy] = await centre(p2, "#od-h3"), [, ty] = await centre(p2, "#od-h1"), cdp = await phone.newCDPSession(p2);
  const touch = (type, y) => cdp.send("Input.dispatchTouchEvent", { type, touchPoints: type === "touchEnd" ? [] : [{ x: cx, y }] });
  await touch("touchStart", cy); for (let k = 1; k <= 10; k++) await touch("touchMove", cy + (ty - 10 - cy) * k / 10); await touch("touchEnd"); await sleep(80);
  check("a finger drags a row too (the page does not scroll instead)", await order(p2) === "Climbing Rent Groceries Books Holiday", await order(p2));
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
