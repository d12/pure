// examples/room.pure end to end against its real server (framework/live.pure under `pure serve --db --push`): the ui.fx
// socket effect, broadcast through the database, and resume after the server restarts.  Two pages: what one says
// shows on both; the server is killed (both say "Reconnecting…" and disable Send) and started again on the same
// database; the first page comes back by itself and gets the history; the second is kept offline, misses a message
// said meanwhile, and on coming back gets it through its cursor, with nothing shown twice.
// Usage: node tests/room-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-room-")), files = path.join(dir, "ui"), db = path.join(dir, "db");
fs.mkdirSync(files);
const L = fs.readFileSync("examples/room.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/room.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(files, "room.wasm"), "--step", "rm.main"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(files, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(files, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(files, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(files, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const sleep = ms => new Promise(r => setTimeout(r, ms));
let srv = null;
const start = async () => {
  srv = spawn("build/pure", ["serve", ...L, "rm.live", "--frame", "live.framer", "--trap", "live.trap", "--push", "rm.push", "--db", db, "--port", String(port), "--files", "ui=" + files], { stdio: ["ignore", "ignore", "inherit"] });
  for (let i = 0; ; i++) { try { await fetch(url); return; } catch (e) { if (i > 200) throw e; await sleep(25); } }
};
const stop = () => new Promise(r => { srv.once("exit", r); srv.kill("SIGKILL"); });
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  await start();
  const browser = await chromium.launch(), errors = [];
  const ctxA = await browser.newContext(), ctxB = await browser.newContext(), a = await ctxA.newPage(), b = await ctxB.newPage();
  for (const p of [a, b]) { p.on("pageerror", e => errors.push(String(e))); await p.goto(url); await p.waitForFunction(() => window.pure); }
  const log = p => p.locator("#rm-log li").allTextContents().then(x => x.join("|"));
  const count = (p, n, timeout = 5000) => p.waitForFunction(n => document.querySelectorAll("#rm-log li").length === n, n, { timeout });
  const status = p => p.textContent("#rm-status");
  await a.waitForFunction(() => document.querySelector("#rm-status").textContent === "Live"); await b.waitForFunction(() => document.querySelector("#rm-status").textContent === "Live");
  check("both pages connect to the real server", await status(a) === "Live" && await status(b) === "Live", [await status(a), await status(b)]);
  await a.fill("#rm-draft", "hello from A"); await a.press("#rm-draft", "Enter");
  await count(b, 1); await count(a, 1);
  check("what A says reaches B through a commit and a push, and A too", await log(b) === "hello from A" && await log(a) === "hello from A", [await log(a), await log(b)]);
  await b.fill("#rm-draft", "hi A"); await b.press("#rm-draft", "Enter"); await count(a, 2); await count(b, 2);
  check("and back", await log(a) === "hello from A|hi A", await log(a));
  await stop();
  await a.waitForFunction(() => document.querySelector("#rm-status").textContent !== "Live", null, { timeout: 3000 });
  check("the server goes down: both say Reconnecting… and Send is disabled", await status(a) === "Reconnecting…" && await status(b) === "Reconnecting…" && await a.isDisabled("#rm-send"), [await status(a), await status(b)]);
  await ctxB.setOffline(true);
  const t0 = Date.now(); await start();
  await a.waitForFunction(() => document.querySelector("#rm-status").textContent === "Live", null, { timeout: 8000 });
  check("restarted on the same database: A comes back by itself, nothing shown twice", await log(a) === "hello from A|hi A", [await log(a), Date.now() - t0]);
  await a.fill("#rm-draft", "while B was away"); await a.press("#rm-draft", "Enter"); await count(a, 3);
  await sleep(300);
  check("B, offline, has not seen it", await log(b) === "hello from A|hi A" && await status(b) === "Reconnecting…", [await log(b), await status(b)]);
  await ctxB.setOffline(false);
  await b.waitForFunction(() => document.querySelector("#rm-status").textContent === "Live", null, { timeout: 40000 });
  await count(b, 3);
  check("B comes back, resumes from its cursor and gets what it missed, once", await log(b) === "hello from A|hi A|while B was away", await log(b));
  check("no page errors", errors.length === 0, errors);
  await browser.close();
})().catch(e => { console.error(e); failed++; }).finally(async () => { if (srv) srv.kill("SIGKILL"); fs.rmSync(dir, { recursive: true, force: true }); console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0); });
