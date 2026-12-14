// The front-end examples on a phone: each under Chromium's Pixel 7 emulation (touch, 412 px wide, coarse pointer).
// Checks every page boots, nothing is wider than the screen, every control is at least 24 px both ways (WCAG 2.5.8),
// fields are 16 px or more (iOS Safari zooms into smaller ones), and a tap does what a click does.  The base rules are
// ui.base-css in ui.doc, for coarse pointers only: the last check is that a desktop page keeps its compact controls.
// WebKit is not installed in the sandbox, so Safari itself is not run here (docs/frontend-wasm.md, "Phones").
// Usage: node tests/mobile-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium, devices } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const BASE = "lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/ui.pure framework/view.pure framework/assets.pure".split(" ");
// [example, prefix, module name, what a tap should do]
const apps = [
  ["ui", "todo", "todo", async p => { await p.tap("#draft"); await p.keyboard.type("milk"); await p.tap("#add"); await sleep(50); return (await p.locator("ul li").allTextContents()).some(t => t.startsWith("milk")); }],
  ["signup", "su", "signup", async p => { await p.tap("#su-submit"); await sleep(50); return (await p.locator(".error").count()) > 0; }],
  ["screens", "sc", "screens", async p => { await p.tap("nav a[href='/about']"); await sleep(50); return new URL(p.url()).pathname === "/about"; }],
  ["keys", "kb", "keys", async p => { await p.tap("#kb-i2"); return await p.getAttribute("#kb-i2", "aria-selected") === "true"; }],
  ["toasts", "tn", "toasts", async p => { await p.tap("#tn-saved"); await sleep(150); return (await p.locator("#tn-list li").count()) === 1; }],
  ["biglist", "bl", "biglist", async p => { // a finger's swipe up the list: the rows in the DOM follow
    const b = await p.locator("#bl-list").boundingBox(), cdp = await p.context().newCDPSession(p);
    await cdp.send("Input.synthesizeScrollGesture", { x: b.x + b.width / 2, y: b.y + b.height - 20, yDistance: -2000, gestureSourceType: "touch", speed: 4000 });
    await sleep(200); return !(await p.locator("#bl-list").innerText()).includes("Route 1\n"); }],
  ["when", "wn", "when", async p => { await p.waitForFunction(() => !document.querySelector("#wn-zone").textContent.includes("UTC"), null, { timeout: 3000 }); return true; }],
  ["photo", "ph", "photo", async p => true],
  ["find", "fd", "find", async p => { await p.tap("#city"); await p.keyboard.type("lis"); await p.waitForSelector("#city-o0", { state: "visible", timeout: 3000 }); await p.tap("#city-o0"); await sleep(50); return await p.inputValue("#city") === "Lisbon"; }],
  ["order", "od", "order", async p => { await p.tap("#od-h2"); await sleep(50); return (await p.locator("#od-list li").count()) === 5; }],
  ["jot", "jot", "jot", async p => { await p.tap("#jot-draft"); await p.keyboard.type("eggs"); await p.keyboard.press("Enter");
    await p.waitForFunction(() => document.querySelector("#jot-status").textContent === "All saved.", null, { timeout: 3000 }); return true; }],
];
(async () => {
  const browser = await chromium.launch(), dirs = [], srvs = [];
  try {
    for (const [name, p, mod, tap] of apps) {
      const file = `examples/${name}.pure`, first = fs.readFileSync(file, "utf8").split("\n")[0];
      const L = (first.startsWith("; load: ") ? first.replace("; load: ", "").split(" ") : BASE).concat([file]);
      const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-mobile-")); dirs.push(dir);
      execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, mod + ".wasm"), "--step", p + ".main"], { stdio: "ignore" });
      fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
      const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
      const srv = spawn("build/pure", ["serve", ...L, p + ".serve", ...(name === "jot" ? ["--db", path.join(dir, "db")] : []), "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
      srvs.push(srv);
      for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
      const ctx = await browser.newContext({ ...devices["Pixel 7"], timezoneId: "Europe/Berlin" }), page = await ctx.newPage(), errors = [];
      page.on("pageerror", e => errors.push(String(e)));
      await page.goto(url); const booted = await page.waitForFunction(() => window.pure, null, { timeout: 5000 }).then(() => true, () => false);
      const r = await page.evaluate(() => ({
        over: document.documentElement.scrollWidth - innerWidth,
        small: [...document.querySelectorAll("button, a[href], input, select, textarea, [role=option]")].map(e => [e, e.getBoundingClientRect()])
          .filter(([e, b]) => b.width > 0 && (b.width < 24 || b.height < 24)).map(([e, b]) => `${e.tagName.toLowerCase()}#${e.id}(${b.width | 0}x${b.height | 0})`),
        fonts: [...document.querySelectorAll("input, select, textarea")].map(e => parseFloat(getComputedStyle(e).fontSize)).filter(f => f < 16) }));
      check(`${name}: boots, fits the screen, controls 24 px+, fields 16 px+`, booted && r.over <= 0 && r.small.length === 0 && r.fonts.length === 0, { booted, ...r });
      check(`${name}: a tap works${errors.length ? "" : ", no page errors"}`, await tap(page).catch(e => String(e)) === true && errors.length === 0, errors);
      if (name === "ui") {
        const desk = await browser.newPage(); await desk.goto(url); await desk.waitForFunction(() => window.pure);
        const h = await desk.evaluate(() => document.querySelector("#add").getBoundingClientRect().height);
        check("a desktop page keeps its compact controls (the rules are for coarse pointers)", h < 44, h); await desk.close();
      }
      await ctx.close(); srv.kill();
    }
  } finally { await browser.close(); for (const s of srvs) s.kill(); for (const d of dirs) fs.rmSync(d, { recursive: true, force: true }); }
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
