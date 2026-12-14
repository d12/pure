// examples/when.pure end to end ("env" in framework/ui.js, lib/zone.pure in Wasm): times in the reader's zone and
// language.  Checks the page asks for the browser's zone and shows each time on its clock (the offset in every
// <time> is the one the browser itself gives for that instant), picks the browser's language, a picked language wins,
// the relative times move with the clock, and the module carries no tz database.
// Usage: node tests/when-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-when-"));
const L = fs.readFileSync("examples/when.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/when.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "when.wasm"), "--step", "wn.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", ...L, "wn.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
// every <time>: does its datetime's offset match what this browser's zone gives for that instant?
const offsetsAgree = page => page.evaluate(() => [...document.querySelectorAll("#wn-list time")].every(t => {
  const d = t.getAttribute("datetime"), s = d.slice(-6), sign = s[0] === "-" ? -1 : 1;
  const off = sign * (parseInt(s.slice(1, 3), 10) * 60 + parseInt(s.slice(4, 6), 10));
  return off === -new Date(d).getTimezoneOffset();
}));
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  // Tokyo, Japanese
  const tokyo = await browser.newContext({ timezoneId: "Asia/Tokyo", locale: "ja-JP" }), p1 = await tokyo.newPage();
  p1.on("pageerror", e => errors.push(String(e)));
  const served = await (await fetch(url, { headers: { "accept-language": "ja" } })).text();
  check("the server renders in the request's language, in UTC", served.includes("UTCの時刻") && served.includes("+00:00"), served.slice(0, 200));
  await p1.goto(url); await p1.waitForFunction(() => window.pure);
  await p1.waitForFunction(() => document.querySelector("#wn-zone").textContent.includes("Asia/Tokyo"), null, { timeout: 3000 });
  check("Tokyo: the page fetched its zone and says so", await p1.textContent("#wn-zone") === "Asia/Tokyoの時刻", await p1.textContent("#wn-zone"));
  check("every time is on Tokyo's clock (+09:00)", await offsetsAgree(p1) && (await p1.getAttribute("#wn-list time", "datetime")).endsWith("+09:00"), await p1.getAttribute("#wn-list time", "datetime"));
  check("relative times in Japanese", (await p1.locator(".rel").allTextContents()).join("|").includes("後") && (await p1.locator(".rel").allTextContents()).join("|").includes("前"), await p1.locator(".rel").allTextContents());
  // New York, French, with a clock the test moves
  const ny = await browser.newContext({ timezoneId: "America/New_York", locale: "fr-FR" }), p2 = await ny.newPage();
  p2.on("pageerror", e => errors.push(String(e)));
  await p2.clock.install();
  await p2.goto(url); await p2.waitForFunction(() => window.pure);
  await p2.waitForFunction(() => document.querySelector("#wn-zone").textContent.includes("New_York"), null, { timeout: 3000 });
  check("New York, French: zone and language from the browser", await p2.textContent("#wn-zone") === "Heures de America/New_York" && await p2.inputValue("#wn-lang") === "fr", [await p2.textContent("#wn-zone"), await p2.inputValue("#wn-lang")]);
  check("every time is on New York's clock", await offsetsAgree(p2) && (await p2.getAttribute("#wn-list time", "datetime")).match(/-0[45]:00$/) !== null, await p2.getAttribute("#wn-list time", "datetime"));
  const first = await p2.textContent("#wn-list li .rel");
  check("relative times in French", first === "dans environ 3 heures", first);
  await p2.clock.fastForward("02:00:00"); await sleep(100);
  check("an hour later by the clock, the relative time moved", await p2.textContent("#wn-list li .rel") === "dans environ une heure" || await p2.textContent("#wn-list li .rel") === "dans environ 1 heure", await p2.textContent("#wn-list li .rel"));
  await p2.selectOption("#wn-lang", "en");
  check("a picked language wins", await p2.textContent("h1") === "Coming up" && await p2.textContent("#wn-zone") === "Times in America/New_York", await p2.textContent("h1"));
  check("the module carries no tz database (one zone comes from the server)", fs.statSync(path.join(dir, "when.wasm")).size < 60000, fs.statSync(path.join(dir, "when.wasm")).size);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
