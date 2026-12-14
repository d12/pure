// portcheck: is a ported page pixel-identical to the original?
// node tools/portcheck.js ORIG_URL PORT_URL OUTDIR [WxH ...]   (docs/porting.md; needs python3 with PIL and numpy)
// For each viewport: full-page screenshots of both (animations off, lazy images forced, fonts ready),
// a per-element snapshot (path, box, computed style, own text), then python's pixdiff.py compares pixels
// and this script compares elements, so a difference is reported with the element and property that cause it.
// PORTCHECK_FIRST_ORIG / PORTCHECK_FIRST_PORT: a URL each side's browser opens first, in the same context (signing in
// as the same user on both, docs/porting-equivalence.md).  PORTCHECK_LOCAL_ONLY=1: requests to any other origin than the
// page's own are refused on both sides (an app's error reporter and analytics never leave the machine; remote images
// are missing on both).
const { chromium } = require('playwright');
const fs = require('fs');
const { execFileSync } = require('child_process');
const [orig, port, out, ...vps] = process.argv.slice(2);
const viewports = (vps.length ? vps : ['375x812', '768x1024', '1280x800', '1920x1080']).map(v => v.split('x').map(Number));
const PROPS = ['display', 'position', 'float', 'visibility', 'opacity', 'font-family', 'font-size', 'font-weight', 'font-style', 'line-height',
  'letter-spacing', 'text-align', 'text-transform', 'text-decoration-line', 'white-space', 'color', 'background-color', 'background-image',
  'margin-top', 'margin-right', 'margin-bottom', 'margin-left', 'padding-top', 'padding-right', 'padding-bottom', 'padding-left',
  'border-top-width', 'border-top-color', 'border-radius', 'box-shadow', 'transform', 'z-index', 'gap', 'grid-template-columns',
  'flex-direction', 'justify-content', 'align-items', 'object-fit', 'overflow'];
const FREEZE = `*,*::before,*::after{animation:none!important;transition:none!important;caret-color:transparent!important;scroll-behavior:auto!important}`;

async function capture(browser, url, w, h, tag) {
  const ctx = await browser.newContext({ viewport: { width: w, height: h }, deviceScaleFactor: 1, reducedMotion: 'reduce' });
  if (process.env.PORTCHECK_LOCAL_ONLY) { const o = new URL(url).origin; await ctx.route(u => u.origin !== o, r => r.abort()); }
  const page = await ctx.newPage();
  const first = process.env[tag === 'orig' ? 'PORTCHECK_FIRST_ORIG' : 'PORTCHECK_FIRST_PORT'];
  if (first) await page.goto(first, { waitUntil: 'networkidle' });
  await page.goto(url, { waitUntil: 'networkidle' });
  await page.addStyleTag({ content: FREEZE });
  await page.evaluate(async () => {
    document.querySelectorAll('img[loading=lazy]').forEach(i => { i.loading = 'eager'; });
    document.querySelectorAll('details').forEach(d => d.removeAttribute('open'));
    await document.fonts.ready;
    await Promise.all([...document.images].map(i => i.complete ? 0 : new Promise(r => { i.onload = i.onerror = r; })));
    window.scrollTo(0, 0);
  });
  await page.waitForTimeout(300);
  const png = `${out}/${tag}-${w}.png`;
  await page.screenshot({ path: png, fullPage: true });
  const snap = await page.evaluate((props) => {
    const res = [];
    const walk = (el, path) => {
      const cs = getComputedStyle(el), r = el.getBoundingClientRect();
      const own = [...el.childNodes].filter(n => n.nodeType === 3).map(n => n.textContent).join('').replace(/\s+/g, ' ').trim();
      res.push({ path, tag: el.tagName.toLowerCase(), box: [r.x, r.y + scrollY, r.width, r.height].map(v => Math.round(v * 10) / 10),
        style: Object.fromEntries(props.map(p => [p, cs.getPropertyValue(p)])), text: own.slice(0, 80),
        attrs: [...el.attributes].map(a => a.name + '=' + a.value).sort().join(' ').slice(0, 400) });
      const seen = {};
      for (const k of el.children) { const t = k.tagName.toLowerCase(); seen[t] = (seen[t] || 0) + 1; walk(k, path + '>' + t + ':' + seen[t]); }
    };
    walk(document.body, 'body');
    return { els: res, height: document.documentElement.scrollHeight, title: document.title,
      head: [...document.head.children].map(e => e.outerHTML.length > 300 ? e.tagName + ' ' + e.outerHTML.length : e.outerHTML) };
  }, PROPS);
  await ctx.close();
  return { png, snap };
}

(async () => {
  fs.mkdirSync(out, { recursive: true });
  const browser = await chromium.launch();
  const report = [];
  for (const [w, h] of viewports) {
    const a = await capture(browser, orig, w, h, 'orig'), b = await capture(browser, port, w, h, 'port');
    const pix = JSON.parse(execFileSync('python3', ['-I', __dirname + '/pixdiff.py', a.png, b.png, `${out}/diff-${w}.png`]).toString());
    const norm = (u) => (s) => s.split(new URL(u).origin).join('ORIGIN');
    const fix = (snap, u) => snap.els.forEach(e => { e.attrs = norm(u)(e.attrs); for (const p in e.style) e.style[p] = norm(u)(e.style[p]); });
    fix(a.snap, orig); fix(b.snap, port);
    const A = new Map(a.snap.els.map(e => [e.path, e])), B = new Map(b.snap.els.map(e => [e.path, e]));
    const missing = [...A.keys()].filter(k => !B.has(k)), extra = [...B.keys()].filter(k => !A.has(k));
    const styleDiffs = [], boxDiffs = [], textDiffs = [], attrDiffs = [];
    for (const [k, e] of A) {
      const f = B.get(k); if (!f) continue;
      for (const p of Object.keys(e.style)) if (e.style[p] !== f.style[p]) styleDiffs.push({ path: k, prop: p, orig: e.style[p], port: f.style[p] });
      if (e.box.some((v, i) => Math.abs(v - f.box[i]) > 0.5)) boxDiffs.push({ path: k, orig: e.box, port: f.box });
      if (e.text !== f.text) textDiffs.push({ path: k, orig: e.text, port: f.text });
      if (e.attrs !== f.attrs) attrDiffs.push({ path: k, orig: e.attrs, port: f.attrs });
    }
    // The first box that moved is the likely cause; later ones usually follow it.
    const r = { viewport: `${w}x${h}`, pixels: pix, heights: [a.snap.height, b.snap.height], elements: [A.size, B.size],
      missing: missing.slice(0, 10), extra: extra.slice(0, 10), styleDiffs: styleDiffs.length, firstStyleDiffs: styleDiffs.slice(0, 10),
      boxDiffs: boxDiffs.length, firstBoxDiff: boxDiffs[0] || null, textDiffs: textDiffs.slice(0, 10), attrDiffs: attrDiffs.length,
      firstAttrDiffs: attrDiffs.slice(0, 5), headSame: JSON.stringify(a.snap.head) === JSON.stringify(b.snap.head) };
    report.push(r);
    console.log(`${r.viewport}: ${pix.diff_pixels} px differ (${pix.diff_pct}%), heights ${r.heights}, elements ${r.elements}, ` +
      `style ${r.styleDiffs}, boxes ${r.boxDiffs}, text ${textDiffs.length}, attrs ${r.attrDiffs}, missing ${missing.length}, extra ${extra.length}`);
  }
  fs.writeFileSync(`${out}/report.json`, JSON.stringify(report, null, 1));
  await browser.close();
})();
