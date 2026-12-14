// examples/photo.pure end to end (framework/upload.pure): `pure serve` renders the page with the app's first step,
// Chromium resumes it in Wasm.  Checks the file input and its accept list, the preview of a picked image, a refused
// type shown by the field with nothing sent, an upload with its progress bar and the server's answer, the server's own
// refusal of a file that only claims to be an image, Cancel, and a file dropped on the field.
// Usage: node tests/upload-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-upload-"));
const L = fs.readFileSync("examples/photo.pure", "utf8").split("\n")[0].replace("; load: ", "").split(" ").concat(["examples/photo.pure"]);
execFileSync("build/pure", ["wasm", ...L, "-o", path.join(dir, "photo.wasm"), "--step", "ph.main", "--gzip"], { stdio: "inherit" });
fs.copyFileSync("framework/ui.min.js", path.join(dir, "ui.js")); fs.copyFileSync("framework/ui-x.min.js", path.join(dir, "ui-x.js")); for (const x of ["ui-y", "ui-net", "ui-dev"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(dir, x + ".js")); fs.copyFileSync("framework/wasm-host.min.js", path.join(dir, "wasm-host.js"));
const port = 20000 + Math.floor(Math.random() * 20000);
const srv = spawn("build/pure", ["serve", ...L, "ph.serve", "--frame", "http.framer", "--trap", "http.trap", "--port", String(port), "--files", "ui=" + dir], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
// a 1x1 PNG, padded after IEND to 300 KB so the upload takes several progress events (decoders ignore the tail)
const png = Buffer.concat([Buffer.from("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==", "base64"), Buffer.alloc(300000)]);
(async () => {
  const url = `http://127.0.0.1:${port}/`;
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [], posts = [];
  { const ctx = await browser.newContext({ javaScriptEnabled: false }), p = await ctx.newPage(); await p.goto(url);
    check("served page has the labelled file input with its accept list", await p.getByLabel("Profile photo").getAttribute("accept") === "image/png,image/jpeg,image/webp", await p.content()); await ctx.close(); }
  const page = await browser.newPage(); page.on("pageerror", e => errors.push(String(e)));
  let delay = 300;
  await page.route("**/photos", async r => { posts.push(r.request().postDataBuffer()); await sleep(delay); try { await r.continue(); } catch (e) {} });
  await page.goto(url); await page.waitForFunction(() => window.pure);
  const input = page.getByLabel("Profile photo"), upload = page.locator("#ph-start");
  await input.setInputFiles({ name: "cat.gif", mimeType: "image/gif", buffer: Buffer.from("GIF89a....") });
  check("a refused type shows by the field", await page.textContent("#ph-err") === "This kind of file isn't accepted." && await input.getAttribute("aria-invalid") === "true", await page.locator(".error").allTextContents());
  await upload.click();
  check("and Upload sends nothing, focusing the field", posts.length === 0 && await page.evaluate(() => document.activeElement.id) === "ph-input", posts.length);
  await input.setInputFiles({ name: "me.png", mimeType: "image/png", buffer: png });
  check("a picked image: name, size, no error", await page.textContent("#ph-file") === "me.png (294 KB)" && await page.locator(".error").count() === 0, await page.textContent("#ph-file"));
  await page.waitForFunction(() => { const i = document.querySelector("img.preview"); return i && i.complete && i.naturalWidth === 1; }, null, { timeout: 3000 }).catch(() => {});
  check("its preview shows from a blob: URL", await page.evaluate(() => { const i = document.querySelector("img.preview"); return !!i && i.src.startsWith("blob:") && i.naturalWidth === 1; }), await page.locator("img").count());
  await upload.click();
  await page.waitForSelector("#ph-progress", { timeout: 2000 });
  check("while sending: progress bar, Cancel, input and Upload disabled", await page.locator("#ph-cancel").count() === 1 && await input.isDisabled() && await upload.isDisabled(), await page.locator("#ph-progress").count());
  await page.waitForSelector("#ph-saved", { timeout: 5000 });
  check("saved: the server's answer", await page.textContent("#ph-saved") === "Saved as image/png, 294 KB." && await page.textContent("#ph-status") === "Uploaded.", await page.textContent("#ph-saved"));
  check("one multipart POST with the file as part photo", posts.length === 1 && posts[0].includes('name="photo"; filename="me.png"') && posts[0].length > 300000, posts.length);
  await page.goto(url); await page.waitForFunction(() => window.pure);
  await input.setInputFiles({ name: "fake.png", mimeType: "image/png", buffer: Buffer.from("<html><script>alert(1)</script>") });
  await upload.click();
  await page.waitForSelector("#ph-err", { timeout: 5000 });
  check("the server refuses a file that only claims to be an image, shown by the field", await page.textContent("#ph-err") === "That file isn't really an image." && await page.evaluate(() => document.activeElement.id) === "ph-input", await page.locator(".error").allTextContents());
  await page.goto(url); await page.waitForFunction(() => window.pure); delay = 3000;
  await input.setInputFiles({ name: "me.png", mimeType: "image/png", buffer: png });
  await upload.click(); await page.waitForSelector("#ph-cancel"); await page.click("#ph-cancel");
  await sleep(200);
  check("Cancel stops it: no progress bar, the file still picked, Upload enabled", await page.locator("#ph-progress").count() === 0 && await page.textContent("#ph-file") === "me.png (294 KB)" && !(await upload.isDisabled()) && await page.locator("#ph-saved").count() === 0, await page.locator("#ph-progress").count());
  await page.evaluate(() => { const d = new DataTransfer(); d.items.add(new File(["\x89PNG"], "dropped.png", { type: "image/png" }));
    const z = document.getElementById("ph"); z.dispatchEvent(new DragEvent("dragover", { bubbles: true, cancelable: true, dataTransfer: d })); z.dispatchEvent(new DragEvent("drop", { bubbles: true, cancelable: true, dataTransfer: d })); });
  check("a file dropped on the field is picked", await page.textContent("#ph-file") === "dropped.png (5 bytes)", await page.textContent("#ph-file"));
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
