// examples/find.pure end to end (framework/combo.pure): a search box with suggestions from the server.  Checks typing
// asks once per pause, the arrow keys move the active option (aria-activedescendant) with focus kept in the box, Enter
// and a click pick, Escape closes, leaving the box closes it, and a slow answer to an earlier text never replaces the
// answer to a later one.
// Usage: node tests/find-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-find-"));
const L = fs.readFileSync("examples/find.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/find.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "find.wasm"), "--step", "fd.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", ...L, "fd.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  const asked = []; page.on("request", r => { if (r.url().includes("/api/find")) asked.push(decodeURIComponent(r.url().split("q=")[1])); });
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const opts = () => page.locator("#city-list [role=option]").allTextContents().then(x => x.join("|"));
  const box = page.locator("#city");
  await box.focus(); await page.keyboard.type("par", { delay: 40 });
  await page.waitForFunction(() => document.querySelectorAll("#city-list [role=option]").length > 0, null, { timeout: 3000 });
  check("typing asks once, after the pause", asked.join(",") === "par", asked);
  check("suggestions show, the box says it is expanded", await opts() === "Paris" && await page.isVisible("#city-o0") && await box.getAttribute("aria-expanded") === "true" && await page.textContent("#city-status") === "1 suggestion", [await opts(), await box.getAttribute("aria-expanded")]);
  await box.fill(""); await page.keyboard.type("on", { delay: 40 }); await page.waitForFunction(() => document.querySelectorAll("#city-list [role=option]").length > 2, null, { timeout: 3000 });
  await page.keyboard.press("ArrowDown"); await page.keyboard.press("ArrowDown");
  const second = (await opts()).split("|")[1];
  check("ArrowDown moves the active option, focus stays in the box", await box.getAttribute("aria-activedescendant") === "city-o1" && await page.getAttribute("#city-o1", "aria-selected") === "true" && await page.evaluate(() => document.activeElement.id) === "city", await box.getAttribute("aria-activedescendant"));
  await page.keyboard.press("Enter");
  check("Enter picks it", await box.inputValue() === second && await page.textContent("#fd-picked") === `You picked ${second}.` && await box.getAttribute("aria-expanded") === "false", [await box.inputValue(), second]);
  await box.fill(""); await page.keyboard.type("to", { delay: 40 }); await page.waitForFunction(() => document.querySelectorAll("#city-list [role=option]").length > 0, null, { timeout: 3000 });
  await page.click("#city-list [role=option]:has-text('Tokyo')"); await page.waitForFunction(() => document.getElementById("city").getAttribute("aria-expanded") === "false", null, { timeout: 2000 }).catch(() => {});
  check("a click picks too, and focus returns to the box", await box.inputValue() === "Tokyo" && await page.evaluate(() => document.activeElement.id) === "city" && await box.getAttribute("aria-expanded") === "false", await box.inputValue());
  await box.fill(""); await page.keyboard.type("ber", { delay: 40 }); await page.waitForFunction(() => document.querySelectorAll("#city-list [role=option]").length > 0, null, { timeout: 3000 });
  await page.keyboard.press("Escape");
  check("Escape closes the list, keeps the text", await box.getAttribute("aria-expanded") === "false" && await box.inputValue() === "ber", await box.getAttribute("aria-expanded"));
  await page.keyboard.press("Escape");
  check("a second Escape clears the box", await box.inputValue() === "", await box.inputValue());
  await page.keyboard.type("mad", { delay: 40 }); await page.waitForFunction(() => document.querySelectorAll("#city-list [role=option]").length > 0, null, { timeout: 3000 });
  await page.keyboard.press("Tab"); await page.waitForFunction(() => document.getElementById("city").getAttribute("aria-expanded") === "false", null, { timeout: 2000 }).catch(() => {});
  check("leaving the box closes the list", await box.getAttribute("aria-expanded") === "false", await box.getAttribute("aria-expanded"));
  // a slow answer for "l" arrives after the answer for "li": the list keeps "li"'s
  await page.route("**/api/find?q=l", async r => { await sleep(900); await r.continue(); });
  const slow = page.waitForResponse(r => /[?&]q=l$/.test(r.url()), { timeout: 5000 });
  await box.fill(""); await box.focus(); await page.keyboard.type("l"); await sleep(400); await page.keyboard.type("i");
  await slow; await sleep(150); // the slow answer has arrived: whatever it would do is done
  check("a slow earlier answer never replaces the later one", (await opts()).split("|").every(x => x.toLowerCase().includes("li")) && (await opts()).length > 0, await opts());
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
