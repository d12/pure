// apps/crux/wasm in Chromium: Crux's climbs list as a Pure front end, served by `pure serve` beside the port of
// Crux (apps/crux) on the fictional demo database (apps/crux/demo.pure).  Signs in as a demo climber, opens the
// list (rendered on the server, resumed in Wasm), filters, searches, sorts, logs a send through Crux's API and
// checks the tick after a reload.  Writes a screenshot to $SHOT if set.
// Usage: node tests/crux-wasm.cjs   (needs playwright and its Chromium; run from the repository root after make;
// reads Crux's public/ for the placeholder image from $CRUX, default ../crux-app, read-only)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "crux-wasm-")), files = path.join(dir, "files"), w = path.join(files, "w");
fs.mkdirSync(w, { recursive: true });
const L = ("lib/bytes.pure lib/ints.pure lib/codec.pure lib/time.pure lib/table.pure lib/pgcopy.pure lib/lockbox.pure lib/search.pure lib/folddata.pure " +
  "lib/json.pure lib/sort.pure lib/jwt.pure framework/http.pure framework/html.pure framework/session.pure framework/assets.pure framework/oidc.pure " +
  "framework/route.pure apps/crux/schema.pure apps/crux/shapes.pure apps/crux/crux.pure apps/crux/social.pure apps/crux/demo.pure").split(" ");
const W = "lib/list.pure framework/ui.pure apps/crux/wasm/climbs.pure apps/crux/wasm/serve.pure".split(" ");
const C = "lib/bytes.pure lib/json.pure lib/sort.pure lib/list.pure framework/http.pure framework/html.pure framework/ui.pure apps/crux/wasm/climbs.pure".split(" ");
const port = 20000 + Math.floor(Math.random() * 20000), base = `http://127.0.0.1:${port}`;
for (const k of ["skey", "fkey"]) fs.writeFileSync(path.join(dir, k), require("crypto").randomBytes(32));
fs.writeFileSync(path.join(dir, "one.txt"), "x\n");
fs.writeFileSync(path.join(dir, "test.conf"), `base-url = ${base}\n`);
const q = { stdio: ["ignore", "ignore", "inherit"] };
execFileSync("build/pure", ["load", ...L, "--db", path.join(dir, "db"), "--rows", "demo.load=" + path.join(dir, "one.txt"), "--key", "fields=" + path.join(dir, "fkey")], q);
execFileSync("build/pure", ["wasm", ...C, "-o", path.join(w, "climbs.wasm"), "--step", "cl.main"], { stdio: "inherit" });
for (const f of ["framework/ui.js", "src/wasm-host.js", "apps/crux/wasm/crux.css"]) fs.copyFileSync(f, path.join(w, path.basename(f)));
const srv = spawn("build/pure", ["serve", ...L, ...W, "cw.main", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--db", path.join(dir, "db"),
  "--config", "apps/crux/crux.conf", "--config", "apps/crux/dev.conf", "--config", path.join(dir, "test.conf"), "--key", "session=" + path.join(dir, "skey"),
  "--key", "fields=" + path.join(dir, "fkey"), "--files", "public=" + path.resolve(process.env.CRUX || "../crux-app", "public"), "--files", "w=" + files], q);
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const names = p => p.locator(".cw-tile strong").allTextContents();
(async () => {
  for (let i = 0; ; i++) { try { await fetch(base + "/up"); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), page = await browser.newPage({ viewport: { width: 900, height: 900 } }), errors = [];
  page.on("pageerror", e => errors.push(String(e))); page.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  await page.goto(base + "/dev/sign_in/7", { waitUntil: "commit" }); // sets the session cookie; /app itself needs Crux's packs
  await page.addInitScript(() => { window.muts = 0; document.addEventListener("DOMContentLoaded", () =>
    new MutationObserver(ms => { if (!window.pure) window.muts += ms.length; }).observe(document.getElementById("pure-root"), { subtree: true, childList: true, attributes: true, characterData: true })); });
  const list = base + "/w/gyms/granite-hall/climbs";
  const t0 = Date.now(); await page.goto(list); await page.waitForFunction(() => window.pure); const boot = Date.now() - t0;
  check("server-rendered list, newest first, no one else's draft", (await names(page)).join("|") === "Roof|Crux|Warmup", await names(page));
  check("resuming in Wasm changes no node", await page.evaluate(() => window.muts) === 0, await page.evaluate(() => window.muts));
  check("grade chips in the gym's colours", await page.locator(".cw-grade").first().getAttribute("style") !== null, "");
  check("a tile opens Crux's climb page", await page.locator(".cw-tile").first().getAttribute("href") === "/app/gyms/granite-hall/climbs/3", await page.locator(".cw-tile").first().getAttribute("href"));
  await page.locator("input[type=search]").click(); await page.keyboard.type("cr", { delay: 10 });
  check("search: by name, as you type", (await names(page)).join("|") === "Crux" && await page.textContent(".cw-count") === "1 of 3 climbs", await names(page));
  check("search: in the address", page.url().endsWith("/climbs?q=cr"), page.url());
  await page.locator("input[type=search]").fill(""); await page.locator("input[type=search]").dispatchEvent("input");
  await page.selectOption("select[data-ev=sort]", "grade");
  check("sort by grade: the gym's scale", (await names(page)).join("|") === "Warmup|Roof|Crux", await names(page));
  const sent = await page.evaluate(async () => (await fetch("/api/send_climb/3", { method: "POST", headers: { "content-type": "application/json" },
    body: JSON.stringify({ send_date: new Date().toISOString().slice(0, 10), send_attempts_count: 2 }) })).status);
  check("log a send through Crux's API", sent === 200, sent);
  await page.goto(list + "?sent=Sent&sort=grade"); await page.waitForFunction(() => window.pure);
  check("reload with filters: only the sent climb, with its tick", (await names(page)).join("|") === "Roof" && await page.locator(".cw-sent").count() === 1, await names(page));
  check("reload with filters: the controls show them", await page.getAttribute(".cw-seg [data-arg=Sent]", "aria-pressed") === "true" && await page.inputValue("select[data-ev=sort]") === "grade", "");
  await page.click(".cw-seg [data-arg=Unsent]");
  check("press Not sent yet", (await names(page)).join("|") === "Warmup|Crux", await names(page));
  await page.locator("input[type=search]").fill("zzz"); await page.locator("input[type=search]").dispatchEvent("input");
  await page.click(".cw-empty button");
  check("nothing matches: Clear filters brings them back", (await names(page)).length === 3 && page.url().endsWith("/climbs?sort=grade"), [await names(page), page.url()]);
  const t = await page.evaluate(() => { const t0 = performance.now(); for (let i = 0; i < 100; i++) window.pure.send("find", "", i % 2 ? "r" : ""); return (performance.now() - t0) / 100; });
  console.log(`page load to resumed: ${boot} ms; step + patch: ${t.toFixed(3)} ms per event (3 climbs, Chromium ${browser.version()})`);
  if (process.env.SHOT) { await page.goto(list); await page.waitForFunction(() => window.pure); await page.screenshot({ path: process.env.SHOT }); }
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
