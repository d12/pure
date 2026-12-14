// examples/keys.pure end to end (data-keydown and view.modal in framework/ui.js): a listbox driven by the keyboard and
// a modal dialog confirming a delete.  Checks arrows/End/Delete reach the app as keys, the dialog opens modally with
// focus on Cancel and kept inside, Escape and a backdrop click cancel, focus returns to the list, and the yes deletes.
// Usage: node tests/keys-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-keys-"));
const L = fs.readFileSync("examples/keys.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/keys.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "keys.wasm"), "--step", "kb.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "kb.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const active = () => page.evaluate(() => document.activeElement.id), list = page.locator("#kb-list"), open = () => page.evaluate(() => { const d = document.getElementById("kb-ask"); return !!d && d.open; });
  await page.keyboard.press("Tab");
  check("Tab reaches the list", await active() === "kb-list", await active());
  await page.keyboard.press("ArrowDown"); await page.keyboard.press("ArrowDown");
  check("arrows move the active option", await list.getAttribute("aria-activedescendant") === "kb-i2" && await page.getAttribute("#kb-i2", "aria-selected") === "true", await list.getAttribute("aria-activedescendant"));
  await page.keyboard.press("End");
  check("End goes to the last", await list.getAttribute("aria-activedescendant") === "kb-i4", await list.getAttribute("aria-activedescendant"));
  await page.keyboard.press("ArrowUp"); await page.keyboard.press("Delete");
  check("Delete opens the dialog modally, focus on Cancel", await open() && await page.textContent("#kb-ask-h") === "Delete Dates?" && await active() === "kb-no", await active());
  await page.keyboard.press("Tab"); await page.keyboard.press("Tab"); await page.keyboard.press("Tab");
  check("Tab stays inside the dialog", ["kb-no", "kb-yes", ""].includes(await active()) && await page.evaluate(() => !document.activeElement.closest("#kb-list")), await active());
  check("the page behind is inert", await page.locator("#kb-delete").click({ timeout: 300, trial: true }).then(() => false, () => true), "clickable");
  await page.keyboard.press("Escape"); await sleep(50);
  check("Escape cancels: dialog gone, nothing deleted, focus back on the list", !(await open()) && await page.locator("[role=option]").count() === 5 && await active() === "kb-list", [await open(), await active()]);
  await page.keyboard.press("Delete"); await page.mouse.click(3, 3); await sleep(50);
  check("a click on the backdrop cancels too", !(await open()) && await page.locator("[role=option]").count() === 5, await open());
  await list.focus(); await page.keyboard.press("Delete"); await page.click("#kb-yes"); await sleep(50);
  check("the yes deletes: item gone, status says so, focus back on the list", !(await open()) && await page.locator("[role=option]").count() === 4 && await page.textContent("#kb-note") === "Deleted Dates." && await active() === "kb-list", [await page.textContent("#kb-note"), await active()]);
  await page.click("#kb-i0"); await page.click("#kb-delete");
  check("the button opens it too, for Apples", await open() && await page.textContent("#kb-ask-h") === "Delete Apples?", await page.textContent("#kb-ask-h"));
  await page.click("#kb-no"); await sleep(50);
  check("Cancel closes it and focus returns to the button", !(await open()) && await active() === "kb-delete", await active());
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
