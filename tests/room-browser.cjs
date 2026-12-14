// examples/room.pure end to end (the ui.fx socket effect in framework/ui.js) against a stand-in WebSocket server
// (Playwright's routeWebSocket, standing in for framework/live.pure).  Checks the socket opens and subscribes from
// cursor 0, messages show, a send goes out and its echo shows, a drop says "Reconnecting…" and disables Send, the
// shim reconnects by itself, the app resubscribes from its cursor, and an overlapping resume shows nothing twice.
// Usage: node tests/room-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-room-"));
const L = fs.readFileSync("examples/room.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/room.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "room.wasm"), "--step", "rm.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "rm.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  // the stand-in: a room of messages with ids; subscribe {after} sends everything after it, again from one earlier to
  // test that the page drops repeats; {say} appends and broadcasts
  const room = [{ id: 1, text: "welcome" }, { id: 2, text: "first!" }], conns = [], heard = [];
  await page.routeWebSocket("**/live", ws => {
    conns.push(ws);
    ws.onMessage(m => { const x = JSON.parse(m); heard.push(x);
      if (x.subscribe) for (const r of room) if (r.id >= x.after) ws.send(JSON.stringify(r)); // >=: overlaps by one
      if (x.say) { const r = { id: room.length + 1, text: x.say }; room.push(r); ws.send(JSON.stringify(r)); } });
  });
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const log = async () => (await page.locator("#rm-log li").allTextContents()).join("|");
  await page.waitForFunction(() => document.querySelectorAll("#rm-log li").length === 2, null, { timeout: 3000 });
  check("opens, subscribes from 0, shows the room", heard[0] && heard[0].subscribe === "room" && heard[0].after === 0 && await log() === "welcome|first!" && await page.textContent("#rm-status") === "Live", [heard, await log()]);
  await page.fill("#rm-draft", "hello"); await page.press("#rm-draft", "Enter");
  await page.waitForFunction(() => document.querySelectorAll("#rm-log li").length === 3, null, { timeout: 3000 });
  check("a send goes out and its echo shows; the field clears", heard.some(x => x.say === "hello") && await log() === "welcome|first!|hello" && await page.inputValue("#rm-draft") === "", [heard, await log()]);
  room.push({ id: 4, text: "missed while away" });
  const t0 = Date.now(); await conns[0].close({ code: 1012, reason: "restart" });
  await page.waitForFunction(() => document.querySelector("#rm-status").textContent !== "Live", null, { timeout: 2000 });
  check("a drop: says Reconnecting… and Send is disabled", await page.textContent("#rm-status") === "Reconnecting…" && await page.isDisabled("#rm-send"), await page.textContent("#rm-status"));
  await page.waitForFunction(() => document.querySelector("#rm-status").textContent === "Live", null, { timeout: 5000 });
  const ms = Date.now() - t0;
  await page.waitForFunction(() => document.querySelectorAll("#rm-log li").length === 4, null, { timeout: 3000 }).catch(() => {});
  check("reconnects by itself after about a second", conns.length === 2 && ms >= 900 && ms < 3000, [conns.length, ms]);
  check("resubscribes from its cursor (3), gets what it missed, shows nothing twice", heard.filter(x => x.subscribe).map(x => x.after).join(",") === "0,3" && await log() === "welcome|first!|hello|missed while away", [heard.filter(x => x.subscribe), await log()]);
  check("no page errors", errors.length === 0, errors);
  console.log(`drop to live again: ${ms} ms`);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
