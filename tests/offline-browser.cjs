// Pages that open with no network (ui.offline, framework/sw.js) on examples/jot.pure.  Checks the worker registers
// and keeps the page's files, a reload with no network opens the last copy of the page and its module (which then
// works: a note added offline waits), the copy is the last one served, and back online the note is saved.
// Usage: node tests/offline-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-offline-")), files = path.join(dir, "ui"), db = path.join(dir, "db");
fs.mkdirSync(files);
const L = fs.readFileSync("examples/jot.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/jot.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(files, "jot.wasm"), "--step", "jot.main"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(files, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(files, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(files, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(files, "wasm-host.js"));
fs.copyFileSync("framework/sw.js", path.join(files, "sw.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const serve = () => spawn("build/pure", ["serve", ...L, "jot.serve", "--db", db, "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + files], { stdio: ["ignore", "ignore", "inherit"] });
let srv = serve();
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], ctx = await browser.newContext(), page = await ctx.newPage();
  page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const kept = () => page.evaluate(async () => { const c = await caches.open("pure-pages"); return (await c.keys()).map(r => new URL(r.url).pathname).sort().join(" "); });
  await page.waitForFunction(async () => { const c = await caches.open("pure-pages"); return (await c.keys()).length >= 5; }, null, { timeout: 5000 }).catch(() => {});
  check("the worker registers and keeps the page, module and shim", await kept() === "/ /jot.wasm /ui-x.js /ui-y.js /ui.js", await kept());
  const items = () => page.locator("#jot-list li").allTextContents().then(x => x.join("|"));
  const add = async t => { await page.fill("#jot-draft", t); await page.press("#jot-draft", "Enter"); };
  await add("milk"); await page.waitForFunction(() => document.querySelector("#jot-status").textContent === "All saved.");
  await page.reload(); await page.waitForFunction(() => window.pure); // online: the page as served now, with milk
  await ctx.setOffline(true); srv.kill(); await sleep(200); // no network, and no server either: whatever opens came from the kept copy
  await page.reload(); const booted = await page.waitForFunction(() => window.pure, null, { timeout: 5000 }).then(() => true, () => false);
  check("with no network the page still opens, from the kept copy, and its module runs", booted && await items() === "milk", [booted, await items()]);
  check("and it knows it is offline", (await page.textContent("#jot-status")).startsWith("Offline"), await page.textContent("#jot-status"));
  await add("eggs");
  check("a note added offline waits", await items() === "milk|eggs (waiting)", await items());
  srv = serve(); for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  await ctx.setOffline(false);
  await page.waitForFunction(() => document.querySelector("#jot-status").textContent === "All saved.", null, { timeout: 15000 });
  const served = await (await fetch(url)).text();
  check("back online it is saved", await items() === "milk|eggs" && served.includes("eggs"), await items());
  const ok = await page.evaluate(async () => { const r = await fetch("/api/notes", { method: "POST", body: "{}" }); const c = await caches.open("pure-pages"); return (await c.keys()).every(k => !k.url.includes("/api/notes")); });
  check("writes never go into the cache", ok, "");
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
