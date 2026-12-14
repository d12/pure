// Hot reload of a Pure front end, end to end: examples/ui.pure (mounted with ui.mount-hot) is built by
// `pure wasm --watch` and served by `pure serve --reload --files`.  The page is used (an item added, a draft typed
// and focused), then the source is saved with a new view and a new field in the model: the open page must show the
// new view with the same items, the same draft, the caret still in the field, without a page load.  A save that
// does not build must leave the page working; fixing it must arrive.
// Usage: node tests/ui-hot.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-hot-")), files = path.join(dir, "files"), src = path.join(dir, "ui.pure");
fs.mkdirSync(files);
const orig = fs.readFileSync("examples/ui.pure", "utf8").replace('(ui.mount "/todo.wasm"', '(ui.mount-hot "/todo.wasm"');
fs.writeFileSync(src, orig);
const L = ["lib/bytes.pure", "lib/json.pure", "framework/http.pure", "framework/html.pure", "framework/ui.pure", "framework/view.pure", "framework/assets.pure", src];
fs.copyFileSync("framework/ui.js", path.join(files, "ui.js")); fs.copyFileSync("framework/ui-x.js", path.join(files, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".js", path.join(files, x + ".js")); fs.copyFileSync("src/wasm-host.js", path.join(files, "wasm-host.js"));
const builds = [];
const watcher = spawn("build/pure", ["wasm", ...L, "-o", path.join(files, "todo.wasm"), "--step", "todo.main", "--watch"], { stdio: ["ignore", "ignore", "pipe"] });
watcher.stderr.on("data", d => builds.push(String(d)));
const port = 20000 + Math.floor(Math.random() * 20000);
const sleep = ms => new Promise(r => setTimeout(r, ms));
let srv, failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const save = s => { fs.writeFileSync(src + ".tmp", s); fs.renameSync(src + ".tmp", src); }; // as editors do
(async () => {
  for (let i = 0; !fs.existsSync(path.join(files, "todo.wasm")); i++) { if (i > 200) throw new Error("no module"); await sleep(25); }
  srv = spawn("build/pure", ["serve", ...L, "todo.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + files, "--reload"], { stdio: ["ignore", "ignore", "inherit"] });
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), p = await browser.newPage(), errors = [], loads = [];
  p.on("pageerror", e => errors.push(String(e))); p.on("console", m => { if (m.type() === "error") errors.push(m.text()); });
  p.on("load", () => loads.push(Date.now()));
  await p.goto(url); await p.waitForFunction(() => window.pure);
  await p.locator("input").click(); await p.keyboard.type("chalk"); await p.keyboard.press("Enter");
  await p.waitForFunction(() => !document.querySelector("form button").disabled);
  await p.keyboard.type("tape"); // a draft, in the focused field
  const items = async () => (await p.locator("li").allTextContents()).join("|");
  const before = await items();

  // a new view and a new field in the model: the state is rebuilt by replaying the page's messages
  const t0 = Date.now();
  save(orig.replace('(. todo.model saving m)) "Add")', '(. todo.model saving m)) "Add item")').replace('(view.text (view.n "li") x)', '(view.text (view.n "li") (bytes.concat "• " x))')
    .replace("(rec todo.model (items (arr bytes)) (draft bytes) (saving int) (note bytes))", "(rec todo.model (items (arr bytes)) (draft bytes) (saving int) (note bytes) (edits int))")
  );
  await p.waitForFunction(() => document.querySelector("form button").textContent === "Add item", null, { timeout: 5000 });
  const ms = Date.now() - t0;
  check("a save reaches the open page: the new view", await p.textContent("form button") === "Add item", await p.textContent("form button"));
  check("the same items, through the new code", await items() === before.split("|").map(x => "• " + x).join("|"), [before, await items()]);
  check("the draft, the focus and the caret are kept", await p.inputValue("input") === "tape" && await p.evaluate(() => document.activeElement === document.querySelector("input") && document.activeElement.selectionStart === 4), await p.inputValue("input"));
  check("no page load: the module was swapped", loads.length === 1 && await p.evaluate(() => window.pure.swaps) === 1, [loads.length, await p.evaluate(() => window.pure.swaps)]);
  const n = before.split("|").length, after = before.split("|").map(x => "• " + x).join("|") + "|• tapesx"; // x: each row's remove button
  await p.keyboard.type("s"); await p.keyboard.press("Enter"); await p.waitForFunction(n => document.querySelectorAll("li").length === n + 1, n);
  check("the new module runs the page", await items() === after, await items());

  // a save that does not build: the page keeps working on the old module; the fix arrives
  const good = fs.readFileSync(src, "utf8");
  save(good + "\n(def todo.oops (\n");
  for (let i = 0; i < 100 && !builds.some(b => b.includes("not built")); i++) await sleep(20); // the watcher's report
  await p.waitForSelector("#pure-dev-error", { timeout: 3000 }).catch(() => {});
  check("a broken save: reported, the page unchanged", builds.some(b => b.includes("not built")) && await p.evaluate(() => window.pure.swaps) === 1, builds.slice(-2));
  check("the build error is shown over the page, with the file and line", await p.locator("#pure-dev-error").count() === 1 && /ui\.pure:\d+/.test(await p.textContent("#pure-dev-error")), await p.locator("#pure-dev-error").count() && await p.textContent("#pure-dev-error"));
  save(good.replace('"Add item")', '"Save")'));
  await p.waitForFunction(() => document.querySelector("form button").textContent === "Save", null, { timeout: 5000 });
  check("the fix arrives, the items still there", await items() === after && await p.evaluate(() => window.pure.swaps) === 2, await items());
  await p.waitForFunction(() => !document.getElementById("pure-dev-error"), null, { timeout: 3000 }).catch(() => {});
  check("and the error box goes away", await p.locator("#pure-dev-error").count() === 0, await p.locator("#pure-dev-error").count());
  await p.reload(); await p.waitForFunction(() => window.pure);
  check("a fresh load is rendered on the server by the new code (pure serve --reload)", await p.textContent("form button") === "Save", await p.textContent("form button"));
  console.log(`save to new view on the page: ${ms} ms`);
  check("no page errors", errors.length === 0, errors);
  await browser.close();
})().catch(e => { console.error(e); failed++; }).finally(() => { if (srv) srv.kill(); watcher.kill(); console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0); });
