// The feed app's home page island (examples/app/client.pure: the server's own timeline and add-post, compiled to Wasm
// with the database in lib/wdb.pure) end to end against `pure serve` with a database.  Checks the island resumes the
// server's page without changing it; a post shows before the server answers and the answer changes nothing; a post the
// post table refuses never leaves the page; offline posts show at once, wait, and are stored once when back; a post
// by someone you follow arrives live.
// Usage: node tests/feed-browser.cjs   (needs playwright and its Chromium; run from the repository root after make)
const { chromium } = require("playwright");
const fs = require("fs"), path = require("path"), os = require("os"), { execFileSync, spawn } = require("child_process");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "pure-feed-")), files = path.join(dir, "ui"), db = path.join(dir, "db"), key = path.join(dir, "key");
fs.mkdirSync(files); fs.writeFileSync(key, require("crypto").randomBytes(64));
execFileSync("build/pure", ["wasm", "examples/app/client.pure", "-o", path.join(files, "feed.wasm"), "--step", "fc.main", "--gzip"], { stdio: "inherit" });
for (const x of ["ui", "ui-x", "ui-y", "ui-net", "ui-dev", "wasm-host"]) fs.copyFileSync("framework/" + x + ".min.js", path.join(files, x + ".js")); // as served: minified (tools/jsmin.py)
const port = 20000 + Math.floor(Math.random() * 20000), url = `http://127.0.0.1:${port}/`;
const srv = spawn("build/pure", ["serve", "examples/app/feed.pure", "main", "--frame", "live.framer", "--trap", "live.trap", "--push", "push", "--db", db,
  "--key", "session=" + key, "--files", "ui=" + files, "--port", String(port)], { stdio: ["ignore", "ignore", "inherit"] });
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failed = 0; const check = (name, ok, got) => { console.log(`${ok ? "ok  " : "FAIL"} ${name}${ok ? "" : "  got " + JSON.stringify(got)}`); if (!ok) failed++; };
const posts = p => p.locator("ul.feed li").allTextContents().then(x => x.map(t => t.replace(/ \d+ \S+ \d\d:\d\d$/, "")).join("|")); // without the time
const status = p => p.textContent("p.sync");
const say = async (p, t) => { await p.fill("textarea[name=body]", t); await p.click("form[data-ev] button"); };
(async () => {
  for (let i = 0; ; i++) { try { await fetch(url); break; } catch (e) { if (i > 100) throw e; await sleep(50); } }
  const browser = await chromium.launch(), errors = [];
  const join = async name => {
    const ctx = await browser.newContext({ serviceWorkers: "block" }), p = await ctx.newPage(); p.on("pageerror", e => errors.push(String(e)));
    await p.goto(url); const f = p.locator("form[action='/join']");
    await f.locator("input[name=name]").fill(name); await f.locator("input[name=email]").fill(name + "@example.com"); await f.locator("input[name=password]").fill("correct horse 1");
    await f.locator("button").click(); await p.waitForSelector("#pure-root"); return [ctx, p];
  };
  const [actx, ada] = await join("ada");
  await ada.evaluate(() => { window.changed = 0; new MutationObserver(m => window.changed += m.length).observe(document.getElementById("pure-root"), { subtree: true, childList: true, attributes: true, characterData: true }); });
  await ada.waitForFunction(() => window.pure); await sleep(200);
  check("the island resumes the server's page without changing it", await ada.evaluate(() => window.changed) === 0, await ada.evaluate(() => window.changed));
  // a post shows at once: the server's answer is held back until it has been seen
  let release; const held = new Promise(r => release = r); let calls = 0;
  await ada.route("**/sync", async r => { if (r.request().method() === "POST") { calls++; await held; } await r.continue(); });
  await say(ada, "hello <world>");
  await ada.waitForFunction(() => document.querySelector("ul.feed li"), null, { timeout: 3000 });
  check("a post shows before the server answers", await posts(ada) === "ada: hello <world>" && await status(ada) === "Sending…", [await posts(ada), await status(ada)]);
  check("with the server's own markup: escaped, its predicted id", (await ada.innerHTML("ul.feed")).includes('<li id="post-1"><a href="/u/ada" data-ev="fc.go" data-pre="fc.pre">ada</a>: hello &lt;world&gt;'), await ada.innerHTML("ul.feed"));
  const shown = async () => (await ada.innerHTML("ul.feed")).replace(/datetime="[^"]*"/g, ""); // the server's clock, not the page's, stamps the post
  const before = await shown(); release();
  await ada.waitForFunction(() => document.querySelector("p.sync").textContent === "", null, { timeout: 3000 });
  check("the server's answer leaves the post as it was shown (same id, same markup)", await shown() === before && calls === 1, [calls, await shown(), before]);
  await ada.unroute("**/sync");
  await say(ada, "   ");
  check("a post the post table refuses never leaves the page", await status(ada) === "not only spaces" && await posts(ada) === "ada: hello <world>", [await status(ada)]);
  // offline: shown at once, waiting, kept; back online, sent once
  await actx.setOffline(true); await ada.waitForFunction(() => window.navigator.onLine === false);
  await say(ada, "on the train"); await say(ada, "tunnel");
  check("offline: posts show at once and wait", await posts(ada) === "ada: tunnel|ada: on the train|ada: hello <world>" && await status(ada) === "Offline: waiting 2", [await posts(ada), await status(ada)]);
  check("and are kept in localStorage", (await ada.evaluate(() => localStorage.getItem("pure.outbox.fc") || "")).includes("tunnel"), "");
  await actx.setOffline(false);
  await ada.waitForFunction(() => document.querySelector("p.sync").textContent === "", null, { timeout: 10000 });
  await ada.reload(); await ada.waitForFunction(() => window.pure);
  check("back online: both stored, once each, in order", await posts(ada) === "ada: tunnel|ada: on the train|ada: hello <world>" && (await ada.textContent("p.count")).startsWith("3 posts"), await posts(ada));
  // live: bob follows ada; ada's next post reaches bob's page without a reload
  const [bctx, bob] = await join("bob"); await bob.waitForFunction(() => window.pure);
  await bob.evaluate(() => fetch("/follow/ada", { method: "POST", headers: { "x-csrf-token": document.querySelector('meta[name="csrf-token"]').content } }));
  await bob.reload(); await bob.waitForFunction(() => window.pure); await sleep(300);
  check("following backfills bob's timeline", (await posts(bob)).split("|").length === 3, await posts(bob));
  await say(ada, "fresh");
  await bob.waitForFunction(() => document.querySelector("ul.feed li")?.textContent.startsWith("ada: fresh"), null, { timeout: 5000 }).catch(() => {});
  check("a post by someone you follow arrives live", (await posts(bob)).startsWith("ada: fresh"), await posts(bob));
  check("no page errors", errors.length === 0, errors);
  await browser.close(); srv.kill(); fs.rmSync(dir, { recursive: true, force: true });
  console.log(failed ? `${failed} failed` : "all passed"); process.exit(failed ? 1 : 0);
})().catch(e => { console.error(e); srv.kill(); process.exit(1); });
