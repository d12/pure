// examples/biglist.pure end to end (framework/vlist.pure, data-scroll and the scroll effect in framework/ui.js): a list of
// 100,000 rows in Chromium.  Checks the page holds only a window of rows, the scrollbar spans the whole list, scrolling
// renders the rows in view (at the end, the last row), a row keeps its node while it stays in view, the jump box
// scrolls to a row, and measures a scroll: step and patch per event, and rows in the DOM.
// Usage: node tests/biglist-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-big-"));
const L = fs.readFileSync("examples/biglist.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/biglist.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "biglist.wasm"), "--step", "bl.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "bl.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], page = await browser.newPage({ viewport: { width: 1000, height: 800 } });
  page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const rows = () => page.locator("#bl-list [role=listitem]").count();
  const texts = () => page.locator("#bl-list [role=listitem]").allTextContents();
  await sleep(100);
  check("only a window of rows is in the page", await rows() < 60 && (await texts())[0].startsWith("Route 1 ·"), await rows());
  check("the scrollbar spans 100,000 rows", await page.evaluate(() => document.getElementById("bl-list").scrollHeight) === 100000 * 32, await page.evaluate(() => document.getElementById("bl-list").scrollHeight));
  check("rows say where they are in the whole list", await page.getAttribute("#bl-list [role=listitem] >> nth=0", "aria-setsize") === "100000", "");
  await page.evaluate(() => { document.getElementById("bl-list").scrollTop = 32 * 50000; });
  await page.waitForFunction(() => [...document.querySelectorAll("#bl-list [role=listitem]")].some(r => r.textContent.startsWith("Route 50001 ·")), null, { timeout: 2000 });
  check("a scroll renders the rows in view", await rows() < 60 && (await texts()).some(t => t.startsWith("Route 50001 ·")) && !(await texts()).some(t => t.startsWith("Route 1 ·")), await rows());
  const kept = await page.evaluate(() => { const r = [...document.querySelectorAll("#bl-list [role=listitem]")].find(r => r.textContent.startsWith("Route 50010 ·")); window.markedRow = r; return !!r; });
  await page.evaluate(() => { document.getElementById("bl-list").scrollTop += 64; }); await sleep(100);
  check("a row still in view keeps its node", kept && await page.evaluate(() => window.markedRow.isConnected && window.markedRow.textContent.startsWith("Route 50010 ·")), "");
  await page.evaluate(() => { const b = document.getElementById("bl-list"); b.scrollTop = b.scrollHeight; });
  await page.waitForFunction(() => [...document.querySelectorAll("#bl-list [role=listitem]")].some(r => r.textContent.startsWith("Route 100000 ·")), null, { timeout: 2000 });
  check("the end shows the last row", (await texts()).at(-1).startsWith("Route 100000 ·"), (await texts()).at(-1));
  await page.fill("#bl-jump", "777"); await page.press("#bl-jump", "Enter");
  await page.waitForFunction(() => [...document.querySelectorAll("#bl-list [role=listitem]")].some(r => r.textContent.startsWith("Route 777 ·")), null, { timeout: 2000 });
  check("the jump box scrolls to route 777", await page.evaluate(() => document.getElementById("bl-list").scrollTop) === 776 * 32, await page.evaluate(() => document.getElementById("bl-list").scrollTop));
  // a measured scroll: 200 positions across the list, each one step and patch (send directly, as the shim does per frame)
  const ms = await page.evaluate(() => { const b = document.getElementById("bl-list"), t0 = performance.now();
    for (let i = 0; i < 200; i++) window.pure.send("bl-list", "", i * 499 * 32 + " " + b.clientHeight); return (performance.now() - t0) / 200; });
  console.log(`scroll: ${ms.toFixed(2)} ms per event (step + patch, 100,000 rows in the model), ${await rows()} rows in the DOM`);
  check("a scroll event costs under 8 ms", ms < 8, ms);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
