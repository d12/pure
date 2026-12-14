// examples/toasts.pure end to end (data-enter/data-leave in framework/ui.js): notices that slide in and fade out.
// Checks a new notice starts with its enter class and loses it, a dismissed one stays inert with its leave class until
// its transition has run and then goes, a fourth pushes out the oldest, they expire by themselves, and with reduced
// motion nothing lingers.
// Usage: node tests/toasts-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-toasts-"));
const L = fs.readFileSync("examples/toasts.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/toasts.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "toasts.wasm"), "--step", "tn.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", ...L, "tn.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  await page.clock.install(); // time runs as usual; the 4 s expiry is fast-forwarded below
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const rows = () => page.evaluate(() => [...document.querySelectorAll("#tn-list li")].map(li => li.firstChild.data + (li.classList.contains("tn-leave") ? "-" : "") + (li.inert ? "!" : "")).join("|"));
  // watch the first notice's class as it arrives: it must start with tn-enter, then lose it
  await page.evaluate(() => { window.seen = []; new MutationObserver(ms => { for (const m of ms) for (const n of m.addedNodes) if (n.tagName === "LI") window.seen.push(n.className); }).observe(document.getElementById("tn-list"), { childList: true }); });
  await page.click("#tn-saved"); await page.waitForFunction(() => window.seen.length > 0, null, { timeout: 3000 }); // the first one waits for ui-x.js
  check("a new notice starts with its enter class", (await page.evaluate(() => window.seen)).join() === "tn-enter", await page.evaluate(() => window.seen));
  await sleep(100);
  check("and loses it two frames later, so the transition runs", await page.getAttribute("#tn-list li", "class") === "" && await page.evaluate(() => getComputedStyle(document.querySelector("#tn-list li")).opacity) !== "0", await page.getAttribute("#tn-list li", "class"));
  await page.click("#tn-list li button[aria-label=Dismiss]");
  check("a dismissed notice stays, inert, fading out", await rows() === "Saved-!" && await page.getAttribute("#tn-list li", "aria-hidden") === "true", await rows());
  await page.click("#tn-sent");
  check("a new one comes after the one leaving", await rows() === "Saved-!|Message sent", await rows());
  await sleep(450);
  check("the leaving one goes once its 0.3 s transition has run", await rows() === "Message sent", await rows());
  await page.click("#tn-saved"); await page.click("#tn-sent"); await page.click("#tn-saved");
  await sleep(450);
  check("a fourth pushes out the oldest", await rows() === "Saved|Message sent|Saved", await rows());
  check("the status list keeps at most three live notices", await page.locator("#tn-list li:not([inert])").count() === 3, await rows());
  await page.clock.fastForward(4000); await page.waitForFunction(() => !document.querySelector("#tn-list li"), null, { timeout: 2000 }).catch(() => {});
  check("they expire by themselves after 4 s", await rows() === "", await rows());
  // reduced motion: notices come and go at once
  const rm = await browser.newPage({ reducedMotion: "reduce" }); rm.on("pageerror", e => errors.push(String(e)));
  await rm.goto(url); await rm.waitForFunction(() => window.pure);
  await rm.click("#tn-saved");
  const cls = await rm.getAttribute("#tn-list li", "class");
  await rm.click("#tn-list li button[aria-label=Dismiss]");
  check("reduced motion: no enter class, and a dismissed notice goes at once", (cls === null || cls === "") && await rm.locator("#tn-list li").count() === 0, cls);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
