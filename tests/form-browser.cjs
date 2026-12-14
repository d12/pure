// examples/signup.pure end to end (framework/form.pure): `pure serve` renders the form with the app's first step,
// Chromium resumes it in Wasm.  Checks that errors appear only once a field is left, that they are tied to their field
// for screen readers, that a bad submit focuses the first invalid field and posts nothing, that a good one posts JSON
// once with the button disabled meanwhile, the server checks a post with the same specs (its codes shown on the fields), and the "taken" answer.
// Usage: node tests/form-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-form-"));
const L = fs.readFileSync("examples/signup.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/signup.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "signup.wasm"), "--step", "su.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js")); // as served: minified (tools/jsmin.py)
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "su.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], posts = [];
  { const ctx = await browser.newContext({ javaScriptEnabled: false }), p = await ctx.newPage(); await p.goto(url);
    check("served page has the labelled fields", await p.getByLabel("Email").count() === 1 && await p.getByLabel("I accept the terms").count() === 1, await p.content()); await ctx.close(); }
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  await page.route("**/signup", async r => { posts.push(r.request().postData()); await sleep(300); await r.continue(); });
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const name = page.getByLabel("Name"), email = page.getByLabel("Email"), button = page.locator("#su-submit");
  await email.click(); await page.keyboard.type("ann", { delay: 10 });
  check("no error while typing a fresh field", await page.locator(".error").count() === 0, await page.locator(".error").allTextContents());
  await page.keyboard.press("Tab");
  check("leaving the field shows its error", await page.textContent("#su-email-err") === "That doesn't look like an email address.", await page.locator(".error").allTextContents());
  check("the error is tied to the field", await email.getAttribute("aria-invalid") === "true" && (await email.getAttribute("aria-describedby")).split(" ").includes("su-email-err"), await email.evaluate(e => e.outerHTML));
  check("focus moved on to the next field", await page.evaluate(() => document.activeElement.id) === "su-age", await page.evaluate(() => document.activeElement.id));
  await button.click();
  check("a bad submit focuses the first invalid field", await page.evaluate(() => document.activeElement.id) === "su-name", await page.evaluate(() => document.activeElement.id));
  check("a bad submit shows every error and posts nothing", await page.locator(".error").count() === 3 && posts.length === 0, await page.locator(".error").allTextContents());
  await name.fill("Ann"); await email.fill("taken@example.com"); await page.getByLabel("I accept the terms").check();
  check("fixed fields lose their errors", await page.locator(".error").count() === 0, await page.locator(".error").allTextContents());
  await button.click();
  check("while sending, the button is disabled", await button.isDisabled(), "enabled");
  await page.waitForFunction(() => document.querySelector("#su-email-err"), null, { timeout: 3000 });
  check("taken: the server's code shows on the email field and focuses it", await page.textContent("#su-email-err") === "That email already has an account." && await page.evaluate(() => document.activeElement.id) === "su-email", await page.locator(".error").allTextContents());
  { let t; const r = await fetch(url + "signup", { method: "POST", headers: { "content-type": "application/json" }, body: '{"name":"","email":"ann","terms":false}' });
    check("the server refuses what the page would, with the same codes", r.status === 422 && (t = await r.text()) === '{"errors":[1,4,0,1]}', t); }
  check("one POST with the values as JSON", posts.length === 1 && posts[0] === '{"name":"Ann","email":"taken@example.com","age":null,"terms":true}', posts);
  await email.fill("ann@example.com"); await page.getByLabel("Age (optional)").fill("40");
  await page.keyboard.press("Enter");
  await page.waitForFunction(() => document.body.textContent.includes("Thanks"), null, { timeout: 3000 });
  check("saved: thanks", posts.length === 2 && posts[1].includes('"age":40'), posts);
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
