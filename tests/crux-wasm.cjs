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
// the port's files, as apps/crux/README.md lists them (the port adds files as it grows)
const L = fs.readFileSync("apps/crux/README.md", "utf8").match(/^L="([^"]+)"/m)[1].split(" ");
const W = "lib/list.pure lib/tzdata.pure lib/tz.pure framework/i18n.pure framework/ui.pure apps/crux/wasm/strings.pure apps/crux/wasm/climbs.pure apps/crux/wasm/climb.pure apps/crux/wasm/gyms.pure apps/crux/wasm/gym.pure apps/crux/wasm/serve.pure".split(" ");
const C = "lib/bytes.pure lib/json.pure lib/sort.pure lib/list.pure lib/time.pure lib/tzdata.pure lib/tz.pure framework/http.pure framework/html.pure framework/i18n.pure framework/ui.pure apps/crux/wasm/strings.pure apps/crux/wasm/climbs.pure".split(" ");
const port = 20000 + Math.floor(Math.random() * 20000), base = `http://127.0.0.1:${port}`;
for (const k of ["skey", "fkey"]) fs.writeFileSync(path.join(dir, k), require("crypto").randomBytes(32));
fs.writeFileSync(path.join(dir, "one.txt"), "x\n");
fs.writeFileSync(path.join(dir, "test.conf"), `base-url = ${base}\n`);
const q = { stdio: ["ignore", "ignore", "inherit"] };
execFileSync("build/pure", ["load", ...L, "--db", path.join(dir, "db"), "--rows", "demo.load=" + path.join(dir, "one.txt"), "--key", "fields=" + path.join(dir, "fkey")], q);
for (const lg of "en fr pt it nl es fi cs vi de".split(" ")) { // one module per screen and language (apps/crux/wasm/strings.LANG.pure)
  const c = C.map(f => f === "apps/crux/wasm/strings.pure" ? `apps/crux/wasm/strings.${lg}.pure` : f), o = { stdio: lg === "en" ? "inherit" : "ignore", env: { ...process.env, PURE_LOAD_LINES: "0" } }; // the files are listed: climbs.pure's own ; load: line would add strings.pure beside strings.LANG.pure
  execFileSync("build/pure", ["wasm", ...c, "-o", path.join(w, `climbs.${lg}.wasm`), "--step", "cl.main"], o);
  for (const [f, e] of [["climb", "cp"], ["gyms", "gs"], ["gym", "gp"]])
    execFileSync("build/pure", ["wasm", ...c, `apps/crux/wasm/${f}.pure`, "-o", path.join(w, `${f}.${lg}.wasm`), "--step", `${e}.main`], o);
}
for (const [f, as] of [["framework/ui.min.js", "ui.js"], ["framework/ui-x.min.js", "ui-x.js"], ["framework/ui-y.min.js", "ui-y.js"], ["framework/ui-net.min.js", "ui-net.js"], ["framework/ui-dev.min.js", "ui-dev.js"], ["framework/wasm-host.min.js", "wasm-host.js"], ["apps/crux/wasm/crux.css", "crux.css"]]) fs.copyFileSync(f, path.join(w, as));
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
  // gym search: type, wait for the pause, the API's answer (accent-insensitive), open the gym's climbs
  await page.goto(base + "/w/gyms"); await page.waitForFunction(() => window.pure);
  await page.locator("input[type=search]").click(); await page.keyboard.type("elan", { delay: 30 });
  await page.waitForSelector(".cw-gym", { timeout: 3000 });
  check("gym search: typing finds Élan Boulders, accent-insensitive", (await page.locator(".cw-gym strong").allTextContents()).join("|") === "Élan Boulders" && page.url().endsWith("/w/gyms?query=elan"), await page.locator(".cw-gym strong").allTextContents());
  await page.locator("input[type=search]").fill("gran"); await page.locator("input[type=search]").dispatchEvent("input");
  await page.waitForFunction(() => document.querySelector(".cw-gym strong")?.textContent === "Granite Hall", null, { timeout: 3000 });
  await page.click(".cw-gym"); await page.waitForURL(/granite-hall\/climbs$/);
  check("gym search: a gym opens its climbs", page.url().endsWith("/w/gyms/granite-hall/climbs"), page.url());
  // the gym page: from the list's back arrow; follow, survives a reload, unfollow
  await page.waitForFunction(() => window.pure); await page.click(".cw-back"); await page.waitForURL(/\/w\/gyms\/granite-hall$/); await page.waitForFunction(() => window.pure);
  check("gym page: from the list's back arrow", await page.textContent("h1") === "Granite Hall", await page.textContent("h1"));
  await page.click("button[data-ev=follow]");
  check("press Follow: Following at once", await page.textContent("button[data-ev=follow]") === "Following", await page.textContent("button[data-ev=follow]"));
  await page.waitForTimeout(300); await page.reload(); await page.waitForFunction(() => window.pure);
  check("after a reload: still Following (Crux saved it)", await page.textContent("button[data-ev=follow]") === "Following", await page.textContent("button[data-ev=follow]"));
  await page.click("button[data-ev=follow]"); await page.waitForTimeout(300); await page.reload(); await page.waitForFunction(() => window.pure);
  check("press Following: unfollowed, also after a reload", await page.textContent("button[data-ev=follow]") === "Follow", await page.textContent("button[data-ev=follow]"));
  if (process.env.SHOT3) await page.screenshot({ path: process.env.SHOT3 });
  const list = base + "/w/gyms/granite-hall/climbs";
  const t0 = Date.now(); await page.goto(list); await page.waitForFunction(() => window.pure); const boot = Date.now() - t0;
  check("server-rendered list, newest first, no one else's draft", (await names(page)).join("|") === "Roof|Crux|Warmup", await names(page));
  check("resuming in Wasm changes no node", await page.evaluate(() => window.muts) === 0, await page.evaluate(() => window.muts));
  check("grade chips in the gym's colours", await page.locator(".cw-grade").first().getAttribute("style") !== null, "");
  check("a tile links to the climb page", await page.locator(".cw-tile").first().getAttribute("href") === "/w/gyms/granite-hall/climbs/3", await page.locator(".cw-tile").first().getAttribute("href"));
  await page.locator("input[type=search]").click(); await page.keyboard.type("cr", { delay: 10 });
  check("search: by name, as you type", (await names(page)).join("|") === "Crux" && await page.textContent(".cw-count") === "Climbs (1/3)", await names(page));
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
  // the climb page: open Crux from the list, log a send in the dialog, see it, undo it
  await page.goto(list); await page.waitForFunction(() => window.pure);
  await page.click(".cw-tile[aria-label=Crux]"); await page.waitForURL(/\/climbs\/2$/); await page.waitForFunction(() => window.pure);
  check("climb page: rendered on the server, resumed", await page.textContent("h1") === "Crux" && await page.locator(".cw-chip", { hasText: "Set by Bo" }).count() === 1, await page.textContent("h1"));
  await page.click("button[data-ev=open]");
  check("press Mark as sent: the dialog, dated today", await page.locator("[role=dialog]").count() === 1 && /^\d{4}-\d{2}-\d{2}$/.test(await page.inputValue("input[name=date]")), await page.inputValue("input[name=date]"));
  await page.fill("input[name=tries]", "0"); await page.click("[role=dialog] button[type=submit]");
  check("no attempts: refused, says why", await page.textContent("[role=dialog] [role=alert]") === "How many attempts did it take?", await page.textContent("[role=dialog] [role=alert]"));
  await page.fill("input[name=tries]", "3"); await page.click("[role=dialog] button[type=submit]");
  await page.waitForFunction(() => !document.querySelector("[role=dialog]") && document.querySelectorAll(".cw-list li").length > 0, null, { timeout: 3000 });
  check("send logged: the dialog closes, it says so, Ada is in the sends", await page.locator(".cw-yours").count() === 1 && (await page.locator(".cw-card li strong").allTextContents()).includes("Ada"), await page.content());
  await page.reload(); await page.waitForFunction(() => window.pure);
  check("after a reload: still sent, Log repeat offered", await page.locator(".cw-yours").count() === 1 && await page.textContent("button[data-ev=open]") === "Log repeat", "");
  await page.click("button[data-ev=undo]"); await page.waitForFunction(() => !document.querySelector(".cw-yours"), null, { timeout: 3000 });
  check("press Undo last send: back to Mark as sent", await page.textContent("button[data-ev=open]") === "Mark as sent", await page.textContent("button[data-ev=open]"));
  // comments: an empty one is refused; one with words is posted, shown, and still there after a reload
  const said = async () => (await page.locator("section:has(h2:text-is('Comments')) li p").allTextContents());
  await page.fill("textarea[name=body]", "   "); await page.click(".cw-compose button[type=submit]");
  check("empty comment: refused, says why", await page.textContent(".cw-compose [role=alert]") === "Must specify a body or attachment.", await page.textContent(".cw-compose [role=alert]"));
  await page.fill("textarea[name=body]", "Heel hook <the> arete & go"); await page.click(".cw-compose button[type=submit]");
  await page.waitForFunction(() => [...document.querySelectorAll(".cw-list li p")].some(p => p.textContent.startsWith("Heel hook")), null, { timeout: 3000 });
  check("post a comment: shown, the box cleared", (await said()).includes("Heel hook <the> arete & go") && await page.inputValue("textarea[name=body]") === "", await said());
  await page.reload(); await page.waitForFunction(() => window.pure);
  check("after a reload: the comment is still there", (await said()).includes("Heel hook <the> arete & go"), await said());
  if (process.env.SHOT2) { await page.click("button[data-ev=open]"); await page.screenshot({ path: process.env.SHOT2 }); }
  console.log(`page load to resumed: ${boot} ms; step + patch: ${t.toFixed(3)} ms per event (3 climbs, Chromium ${browser.version()})`);
  if (process.env.SHOT) { await page.goto(list); await page.waitForFunction(() => window.pure); await page.screenshot({ path: process.env.SHOT }); }
  // Crux's languages: the preferred_app_language cookie picks French; the server and the Wasm module both speak it
  await page.context().addCookies([{ name: "preferred_app_language", value: "fr", url: base }]);
  await page.goto(list + "?q=cr"); await page.waitForFunction(() => window.pure);
  check("French from Crux's cookie, on the server", await page.textContent("h1") === "Blocs" && await page.textContent(".cw-count") === "Blocs (1/3)", await page.textContent(".cw-count"));
  await page.fill("input[type=search]", "");
  await page.waitForFunction(() => document.querySelector(".cw-count").textContent === "Blocs (3)", null, { timeout: 3000 }).catch(() => {});
  check("French in the browser too, after an event", await page.textContent(".cw-count") === "Blocs (3)" && await page.textContent("[aria-pressed=true]") === "Tous les blocs", [await page.textContent(".cw-count"), await page.textContent("[aria-pressed=true]")]);
  if (process.env.SHOT4) await page.screenshot({ path: process.env.SHOT4 });
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
