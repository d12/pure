# Porting pages to Pure, checked to the pixel

Status: tools built (December 2026). `tools/html2pure.py` turns a rendered page into `framework/html.pure` builders; `tools/portcheck.js` says whether a port renders exactly like the original and, when it does not, which element and which property differ.

## Method

1. Render the original page (`curl` the live URL, or the old app locally) and serve that HTML as the reference.
2. `python3 tools/html2pure.py page.html app > page.pure` writes one definition per large subtree (`app.p0` ..., `app.page`, `app.doctype`). Inline style, JSON-LD and scripts become `html.style`, `html.json-script` and `html.script` with the script's pin (its CSP hash) computed. This is a snapshot: the next step is to replace text with catalog lookups (`framework/i18n.pure`) and data, one partial at a time.
3. Serve the port (`pure serve ... --files public=DIR` for its static files) and run
   `node tools/portcheck.js http://REF/page http://PORT/page OUTDIR [WxH ...]` (default 375x812 768x1024 1280x800 1920x1080).
4. Repeat 2 and 3 until every viewport reports 0.

For each viewport portcheck takes full-page screenshots of both pages, with animations and transitions off, lazy images loaded, fonts ready and `<details>` closed. `tools/pixdiff.py` (PIL, numpy) counts pixels that differ by more than 2 in any channel and writes `OUTDIR/diff-W.png`: the reference in grey, with differences in red. It also lists the bands of rows that differ. Separately, every element is matched by its DOM path (`body>div:1>main:1>section:3`). portcheck compares 39 computed style properties, the box, the element's own text and its attributes, with both origins written `ORIGIN`. `OUTDIR/report.json` holds the counts, the first 10 style differences and the first box that moved. The first moved box is usually the cause, and later ones follow from it. Pixels alone say where a difference is. The element diff says why.

## Measured on a production marketing page (Crux's cruxapp.ca/en: 93 KB of HTML, 595 elements, inline CSS and JS, no bundle)

Sandbox Xeon, headless Chromium 158, Lighthouse 12.8 mobile with simulated throttling, 3 runs each.

| | Live (Rails 8 behind Cloudflare) | The same HTML, local static server with gzip | Pure (`pure serve`, 2 workers) |
|---|---|---|---|
| Lighthouse performance | 100 | 100 | 99 to 100 |
| LCP | 1.23 to 1.52 s | 1.28 s | 1.20 to 1.28 s |
| TBT | 5 to 15 ms | 0 to 60 ms | 0 to 106 ms (sandbox noise) |
| CLS | 0 | 0 | 0 |
| HTML on the wire | 22.2 KB gzip | 22.1 KB | 24.1 KB (`http.compress`, level 1) |
| Server time per page | 9.5 ms (`x-runtime`) | - | 0.3 ms render; 3,224 req/s uncompressed with the load generator on the same 4 cores |

portcheck on the port: 0 differing pixels and 0 element differences at all four viewports. Planted faults:

- One CSS rule's `padding-top` 72 px changed to 74 px. 0 pixels differ at 375 px, because a media query overrides the rule on phones. At 1280 px 14% of pixels differ, and the first style difference reported is `body>div:1>main:1>section:1 padding-top 72px vs 74px`.
- Inline CSS and JS through `html.text`, which was all the framework offered before `html.style` and `html.script`: 50 to 69% of pixels differ. The first difference is `body font-family: Roboto, ... vs "Times New Roman"`, because the escaped quotes broke the font stack.

What the port found missing, now fixed:

- Inline style, script and JSON-LD: `html.style`, `html.json-script` and `html.script` (`docs/web.md`). The page's script pin equals the hash in its live CSP header.
- Sealed records could be built by `html.*` definitions in any file. They now belong to their file (`docs/web.md`, Sealed fields).
- No compression at run time. The 91 KB hero SVG went out raw and LCP was 220 ms worse. Assets without a prebuilt variant are now compressed once per worker (Brotli, or gzip for clients without `br`), and `http.compress` does the same for dynamic responses (`docs/assets.md`, `docs/compression.md`).

Still missing:

- Whole-document scripting from the Wasm front end. The page's JS sets cookies, sends a beacon and closes `<details>` menus anywhere on the page. `framework/ui` owns one mounted region and has none of those effects. Compiling this page's view to Wasm gives a 96 KB module (26.6 KB gzip) to replace about 3 KB of gzipped JS, so a page like this keeps its small script (`html.script`).

For a single-page app on both servers with the same data, `PORTCHECK_FIRST_ORIG`/`PORTCHECK_FIRST_PORT` open a URL first in the same browser context (sign in as the same user) and `PORTCHECK_LOCAL_ONLY=1` refuses requests to other origins on both sides, so an error reporter never leaves the machine (`docs/porting-equivalence.md`).

## Limits of the check

- Pages must be deterministic. Content that changes between requests (rotating logos, counters, dates) has to be pinned on both sides first, or it shows up as a difference.
- Only the initial render is compared. Open menus, hover states and pages after interaction need a script that brings both pages to the same state before capturing (not built yet).
- Elements are matched by path, so one inserted wrapper shifts the paths below it. Read `missing` and `extra` in the report first.
