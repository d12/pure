// examples/ui.pure in Chromium: the todo app compiled to WebAssembly (pure wasm --step todo.main), run by
// framework/ui.js over src/wasm-host.js, against a stand-in for POST /todos.  Presses buttons, types (key by key,
// so every keystroke is a step and a patch), and checks the page, the requests and the focus.
// Usage: node tests/ui-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const http = require("http"), fs = require("fs"), path = require("path"), os = require("os"), { execFileSync } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-ui-"));
const L = "lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/ui.pure examples/ui.pure".split(" ");
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "todo.wasm"), "--step", "todo.main"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.js", path.join(dir, "ui.js")); fs.copyFileSync("src/wasm-host.js", path.join(dir, "wasm-host.js"));
fs.writeFileSync(path.join(dir, "index.html"), `<!doctype html><meta charset="utf-8"><title>todo</title><div id="pure-root"></div>
<script type="module">import { start } from "./ui.js"; window.app = await start(document.getElementById("pure-root"), "./todo.wasm"); window.ready = 1;</script>`);
const posts = [];
const types = { ".html": "text/html", ".js": "text/javascript", ".wasm": "application/wasm" };
const srv = http.createServer((q, r) => {
  if (q.method === "POST" && q.url === "/todos") { let b = ""; q.on("data", c => b += c); q.on("end", () => { posts.push(b); const fail = JSON.parse(b).title === "fail";
    setTimeout(() => { r.writeHead(fail ? 500 : 201, { "content-type": "application/json" }); r.end("{}"); }, 300); }); return; }
  const f = path.join(dir, q.url === "/" ? "index.html" : q.url.slice(1)); if (!fs.existsSync(f)) { r.writeHead(404); r.end(); return; }
  r.writeHead(200, { "content-type": types[path.extname(f)] || "application/octet-stream" }); r.end(fs.readFileSync(f));
});
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  await new Promise(r => srv.listen(0, r)); const url = `http://127.0.0.1:${srv.address().port}/`;
  const browser = await chromium.launch(), page = await browser.newPage(); const errors = [];
  page.on("pageerror", e => errors.push(String(e))); page.on("console", m => { if (m.type() === "error" && !m.text().startsWith("Failed to load resource")) errors.push(m.text()); }); // the stand-in answers 500 on purpose once
  await page.goto(url); await page.waitForFunction(() => window.ready === 1);
  const input = page.locator("input[aria-label='New item']"), add = page.locator("form button");
  check("renders the form", await input.count() === 1 && await add.isEnabled(), await page.innerHTML("#pure-root"));
  await input.click(); await page.keyboard.type("milk", { delay: 10 });
  check("typing keeps focus and value", await input.evaluate(e => e === document.activeElement && e.value) === "milk", await input.inputValue());
  await page.keyboard.press("Enter");
  check("press Add: the item appears", (await page.locator("li").allTextContents()).join("|") === "milkx", await page.locator("li").allTextContents());
  check("press Add: the field is cleared", await input.inputValue() === "", await input.inputValue());
  check("press Add: Add is disabled while saving", await add.isDisabled(), "enabled");
  await page.waitForFunction(() => !document.querySelector("form button").disabled, null, { timeout: 3000 });
  check("press Add: exactly one POST with the title", posts.length === 1 && posts[0] === '{"title":"milk"}', posts);
  await input.click(); await page.keyboard.type("fail"); await page.keyboard.press("Enter");
  await page.waitForFunction(() => document.querySelector("[role=status]").textContent !== "", null, { timeout: 3000 });
  check("a failed save says so", await page.textContent("[role=status]") === "Could not save. Try again.", await page.textContent("[role=status]"));
  await input.click(); await page.keyboard.type("<img src=x onerror=alert(1)>"); await page.keyboard.press("Enter");
  await page.waitForFunction(() => !document.querySelector("form button").disabled, null, { timeout: 3000 });
  check("text is escaped: no img element", await page.locator("li img").count() === 0 && (await page.locator("li").last().textContent()).startsWith("<img"), await page.innerHTML("ul"));
  await page.locator("li button").first().click();
  check("press x: the first item goes", (await page.locator("li").allTextContents()).map(t => t.slice(0, -1)).join("|") === "fail|<img src=x onerror=alert(1)>", await page.locator("li").allTextContents());
  const t = await page.evaluate(() => { const r = document.getElementById("pure-root"), t0 = performance.now(); for (let i = 0; i < 200; i++) window.app.send("typed", "", "x".repeat(i)); return (performance.now() - t0) / 200; });
  console.log(`step + patch: ${t.toFixed(3)} ms per event (200 events, Chromium ${browser.version()})`);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.close(); fs.rmSync(dir, { recursive: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); process.exit(1); });
