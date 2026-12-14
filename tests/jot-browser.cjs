// examples/jot.pure end to end (framework/outbox.pure; recall/store and "net" in framework/ui.js) against its server
// with a database.  Checks a note saves online; offline, notes show as waiting and are kept; a reload keeps them;
// back online they are sent in order; a server answer lost on the way is retried and the server stores the note once.
// Usage: node tests/jot-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-jot-")), files = path.join(dir, "ui"), db = path.join(dir, "db");
fs.mkdirSync(files);
const L = fs.readFileSync("examples/jot.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/jot.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(files, "jot.wasm"), "--step", "jot.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(files, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(files, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(files, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(files, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", ...L, "jot.serve", "--db", db, "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + files], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const serverNotes = async () => { const h = await (await fetch(url)).text(); const m = h.match(/data-flags="([^"]*)"/); return JSON.parse(m[1].replace(/&quot;/g, '"').replace(/&#39;/g, "'").replace(/&amp;/g, "&")).notes; };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], ctx = await browser.newContext({ serviceWorkers: "block" }), page = await ctx.newPage(); // the routes below must see every request: tests/offline-browser.cjs runs the worker
  page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const items = () => page.locator("#jot-list li").allTextContents().then(x => x.join("|"));
  const status = () => page.textContent("#jot-status");
  const add = async t => { await page.fill("#jot-draft", t); await page.press("#jot-draft", "Enter"); };
  await add("milk"); await page.waitForFunction(() => document.querySelector("#jot-status").textContent === "All saved.", null, { timeout: 3000 });
  check("online: a note saves", await items() === "milk" && (await serverNotes()).join("|") === "milk", await items());
  await ctx.setOffline(true); await page.waitForFunction(() => document.querySelector("#jot-status").textContent.startsWith("Offline"), null, { timeout: 3000 });
  await add("eggs"); await add("bread");
  check("offline: notes show at once, waiting", await items() === "milk|eggs (waiting)|bread (waiting)" && await status() === "Offline. 2 notes will be saved when you're back.", [await items(), await status()]);
  check("and are kept in localStorage", (await page.evaluate(() => localStorage.getItem("pure.outbox.jot") || "")).includes("bread"), "");
  // a reload: the page comes from the server (the route lets it through while the context is offline), the waiting notes come back from storage
  await page.route("**/api/notes", r => r.abort()); await ctx.setOffline(false);
  await page.reload(); await page.waitForFunction(() => window.pure);
  await page.waitForFunction(() => document.querySelectorAll("#jot-list li.pending").length === 2, null, { timeout: 3000 });
  check("after a reload the waiting notes are still there, in order", await items() === "milk|eggs (waiting)|bread (waiting)", await items());
  check("while the server cannot be reached they stay waiting", (await serverNotes()).join("|") === "milk" && (await status()).startsWith("Saving 2 notes"), [await serverNotes(), await status()]);
  // the server gets the first one but its answer is lost: the outbox sends it again, the server answers as before
  let lost = 0; await page.unroute("**/api/notes");
  await page.route("**/api/notes", async r => { if (!lost++) { await r.fetch(); await r.abort(); } else await r.continue(); });
  await page.waitForFunction(() => document.querySelector("#jot-status").textContent === "All saved.", null, { timeout: 15000 });
  check("back: sent in order, each saved", await items() === "milk|eggs|bread", await items());
  check("the note whose answer was lost was stored once", (await serverNotes()).join("|") === "milk|eggs|bread" && lost >= 3, [await serverNotes(), lost]);
  check("nothing left in storage to send", !(await page.evaluate(() => localStorage.getItem("pure.outbox.jot") || "")).includes("bread"), "");
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
