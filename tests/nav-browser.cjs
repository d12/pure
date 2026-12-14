// examples/screens.pure end to end (framework/nav.pure): screens in one front end.  Checks deep links and status codes
// without JavaScript, that a click changes the screen and the address without a page load, focuses the new heading
// and sets the tab's title, that back and forward work and keep the filter, and that a ctrl-click is left to the
// browser (a new tab, this page unchanged).
// Usage: node tests/nav-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-nav-"));
const L = fs.readFileSync("examples/screens.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/screens.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "screens.wasm"), "--step", "sc.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js")); // as served: minified (tools/jsmin.py)
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "sc.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const base = `http://127.0.0.1:${port}`;
  for (let i = 0; ; i++) { try { await fetch(base + "/"); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  { const ctx = await browser.newContext({ javaScriptEnabled: false }), p = await ctx.newPage();
    const r = await p.goto(base + "/notes/1");
    check("deep link: the note's screen, served", r.status() === 200 && await p.textContent("h1") === "Climbing plan" && await p.title() === "Climbing plan", await p.content());
    const r2 = await p.goto(base + "/notes/9");
    check("unknown note: 404 and the not-found screen", r2.status() === 404 && await p.textContent("h1") === "Not found", r2.status());
    await ctx.close(); }
  const ctx = await browser.newContext(), page = await ctx.newPage(); page.on("pageerror", e => errors.push(String(e)));
  const enc = []; page.on("response", r => { if (r.url().endsWith(".wasm")) enc.push(r.headers()["content-encoding"]); });
  await page.goto(base + "/"); await page.waitForFunction(() => window.pure); await page.evaluate(() => (window.marker = 1));
  await page.getByLabel("Filter notes").fill("plan");
  check("the filter filters", (await page.locator("main li").allTextContents()).join("|") === "Climbing plan", await page.locator("main li").allTextContents());
  await page.getByRole("link", { name: "Climbing plan" }).click();
  await page.waitForFunction(() => document.querySelector("h1").textContent === "Climbing plan");
  check("click: the address changes", new URL(page.url()).pathname === "/notes/1", page.url());
  check("click: no page load", await page.evaluate(() => window.marker) === 1, "reloaded");
  check("click: the heading has focus and the tab its title", await page.evaluate(() => document.activeElement.tagName) === "H1" && await page.title() === "Climbing plan", [await page.evaluate(() => document.activeElement.tagName), await page.title()]);
  await page.goBack(); await page.waitForFunction(() => document.querySelector("h1").textContent === "Notes");
  check("back: the list, filter kept, no page load", await page.getByLabel("Filter notes").inputValue() === "plan" && await page.evaluate(() => window.marker) === 1, await page.getByLabel("Filter notes").inputValue());
  await page.goForward(); await page.waitForFunction(() => document.querySelector("h1").textContent === "Climbing plan");
  check("forward: the note again", new URL(page.url()).pathname === "/notes/1", page.url());
  await page.getByRole("link", { name: "About" }).click(); await page.waitForFunction(() => document.querySelector("h1").textContent === "About");
  const [tab] = await Promise.all([ctx.waitForEvent("page"), page.getByRole("link", { name: "Notes" }).first().click({ modifiers: ["Control"] })]);
  await tab.waitForLoadState();
  check("ctrl-click: a new tab on the link, this page unchanged", new URL(tab.url()).pathname === "/" && await page.textContent("h1") === "About", [tab.url(), await page.textContent("h1")]);
  check("the module came gzipped (pure wasm --gzip)", enc[0] === "gzip", enc);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
