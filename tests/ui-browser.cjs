// examples/ui.pure end to end: `pure serve` renders the page with the app's own first step (server rendering), serves
// the module (pure wasm --step todo.main), framework/ui.js and src/wasm-host.js, and answers POST /todos; Chromium
// resumes the page in Wasm.  Checks the page without JavaScript, that resuming changes no node, that typing before
// the module loads is kept, then presses buttons, types (key by key: every keystroke is a step and a patch), and
// checks the page, the requests and the focus.
// Usage: node tests/ui-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-ui-"));
const L = "lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/ui.pure framework/view.pure framework/assets.pure examples/ui.pure".split(" ");
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "todo.wasm"), "--step", "todo.main"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js")); // as served: minified (tools/jsmin.py)
for (const [min, ...args] of [["framework/ui.min.js", "framework/ui.js", "./wasm-host.js=src/wasm-host.js"], ["framework/ui-x.min.js", "framework/ui-x.js"], ["framework/ui-y.min.js", "framework/ui-y.js"], ["framework/ui-net.min.js", "framework/ui-net.js"], ["framework/ui-dev.min.js", "framework/ui-dev.js"], ["framework/wasm-host.min.js", "src/wasm-host.js"]]) // the minified copies are current
  if (execFileSync("python3", ["tools/jsmin.py", ...args]).toString() !== fs.readFileSync(min, "utf8")) { console.log("FAIL " + min + " is stale: python3 tools/jsmin.py " + args.join(" ") + " > " + min); process.exit(1); }
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "todo.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
const posts = []; // seen by Playwright on the way out; replies are held 300 ms so "while saving" is observable
const slowTodos = page => page.route("**/todos", async r => { posts.push(r.request().postData()); await sleep(300); await r.continue(); });
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(); const errors = [];
  const watch = p => { p.on("pageerror", e => errors.push(String(e))); p.on("console", m => { if (m.type() === "error" && !m.text().startsWith("Failed to load resource")) errors.push(m.text()); }); }; // the server answers 500 on purpose once
  { // without JavaScript: the server's page is the app's view
    const ctx = await browser.newContext({ javaScriptEnabled: false }), p = await ctx.newPage(); await p.goto(url);
    check("served page shows the saved items and the form", (await p.locator("li").allTextContents()).join("|") === "breadx" && await p.locator("input[aria-label='New item']").count() === 1, await p.content());
    await ctx.close();
  }
  { // resuming: no node added, removed or changed by the first step; typing while the module loads is kept
    const p = await browser.newPage(); watch(p); await slowTodos(p);
    let release; const gate = new Promise(r => release = r);
    await p.route("**/todo.wasm", async r => { await gate; await r.continue(); });
    await p.addInitScript(() => { window.muts = []; document.addEventListener("DOMContentLoaded", () =>
      new MutationObserver(ms => { if (!window.pure) for (const m of ms) window.muts.push(m.target.nodeName + ":" + m.type + ":" + (m.attributeName || "")); })
        .observe(document.getElementById("pure-root"), { subtree: true, childList: true, attributes: true, characterData: true })); });
    await p.goto(url); await p.locator("li").first().evaluate(e => (window.marked = e));
    await p.locator("input").click(); await p.keyboard.type("early");
    release(); await p.waitForFunction(() => window.pure);
    check("resuming changes no node (apart from the replayed field's value)", (await p.evaluate(() => window.muts.filter(m => m !== "INPUT:attributes:value"))).length === 0 && await p.evaluate(() => document.querySelector("li") === window.marked), await p.evaluate(() => window.muts));
    check("typed before load: kept, and in the model", await p.locator("input").inputValue() === "early" && await p.locator("input").getAttribute("value") === "early", await p.locator("input").inputValue());
    await p.keyboard.press("Enter");
    check("typed before load: Add sends it", (await p.locator("li").allTextContents()).join("|") === "breadx|earlyx", await p.locator("li").allTextContents());
    await p.waitForFunction(() => !document.querySelector("form button").disabled, null, { timeout: 3000 }); posts.length = 0; await p.close();
  }
  const page = await browser.newPage(); watch(page); await slowTodos(page);
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const input = page.locator("input[aria-label='New item']"), add = page.locator("form button");
  check("resumed: the form works", await input.count() === 1 && await add.isEnabled(), await page.innerHTML("#pure-root"));
  await input.click(); await page.keyboard.type("milk", { delay: 10 });
  check("typing keeps focus and value", await input.evaluate(e => e === document.activeElement && e.value) === "milk", await input.inputValue());
  await page.keyboard.press("Enter");
  check("press Add: the item appears", (await page.locator("li").allTextContents()).join("|") === "breadx|milkx", await page.locator("li").allTextContents());
  check("press Add: the field is cleared", await input.inputValue() === "", await input.inputValue());
  check("press Add: Add is disabled while saving", await add.isDisabled(), "enabled");
  await page.waitForFunction(() => !document.querySelector("form button").disabled, null, { timeout: 3000 });
  check("press Add: exactly one POST with the title", posts.length === 1 && posts[0] === '{"title":"milk"}', posts);
  await input.click(); await page.keyboard.type("fail"); await page.keyboard.press("Enter");
  await page.waitForFunction(() => document.querySelector("[role=status]").textContent !== "", null, { timeout: 3000 });
  check("a failed save says so", await page.textContent("[role=status]") === "Could not save. Try again.", await page.textContent("[role=status]"));
  await input.click(); await page.keyboard.type("<img src=x onerror=alert(1)>"); await page.keyboard.press("Enter");
  await page.waitForFunction(() => !document.querySelector("form button").disabled, null, { timeout: 3000 });
  check("text is escaped: no img element", await page.locator("li img").count() === 0 && (await page.locator("li").last().textContent()).startsWith("<img"), await page.innerHTML("ul"));
  await page.locator("li button").first().click();
  check("press x: the first item goes", (await page.locator("li").allTextContents()).map(t => t.slice(0, -1)).join("|") === "milk|fail|<img src=x onerror=alert(1)>", await page.locator("li").allTextContents());
  const t = await page.evaluate(() => { const r = document.getElementById("pure-root"), t0 = performance.now(); for (let i = 0; i < 200; i++) window.pure.send("typed", "", "x".repeat(i)); return (performance.now() - t0) / 200; });
  console.log(`step + patch: ${t.toFixed(3)} ms per event (200 events, Chromium ${browser.version()})`);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
