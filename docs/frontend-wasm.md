# A front end in Pure, compiled to WebAssembly: an evaluation

Nat asked (December 2026): with a front end written in Pure and compiled to WebAssembly, can we test what happens when a button is pressed? How much of a front end can be pure and covered by the same guarantees (tests, proofs, test selection, hot reload)? Does it work on 99.9% of devices? Does the download get bigger or smaller?

This document answers with measurements where they could be taken, and with estimates (marked as such) where they could not. The prototype is `examples/ui.pure`: a small todo front end written in the Elm architecture. Its tests and proofs pass today on the native back ends. The Wasm back end does not exist yet.

## Status (December 2026)

Nat approved building it. Stage 1 has landed: `src/wasm.c` is a third back end. `pure wasm FILES -o OUT.wasm FN...` writes one module with no imports. It uses the native block layout and ARM64 arithmetic, with division guarded where Wasm would trap. `pure wasm-check FILES` (and `make wasm-check`) runs every test natively and in Wasm under node and compares the results word for word.

- **Differential run:** over every `examples/`, `lib/` and `framework/` file (83 files), 4,482 tests ran. 3,863 agree, 0 differ, and 619 trap in Wasm. Every trap is a test that reaches a primitive with no Wasm version: the database (`db-*`), blobs, `blake3`, and keyed crypto (`mac`, `sign`, `encrypt`). The keyed primitives are server-only by design, since their keys never leave the runtime. The array primitives the language needs are in the module as hand-written Wasm: `set`/`bset` (copying and in place), `flat`, `bytes-same`, and `order-ints`/`order-bytes` (a stable merge sort).
- **Size, measured:** the todo app's module (`todo.update`, `todo.view`, `todo.decode`, `todo.init` and everything they reach) is 9,678 bytes, **3,938 bytes gzipped**. That beats the estimate below (6.9 KB of x86-64 code gzipped): Wasm is denser than Pure's x86-64 output.

Stage 2 has landed too, and the todo app runs in Chromium:

- **The browser host (core).** `pure wasm ... --step ENTRY` is the browser's counterpart of `pure run`. ENTRY takes one record and returns one, bound by field name. The input has `state` (any type, the zero value first), `in` (bytes from the page), `now` and `step`; the output has `state` and `out` (bytes to the page). Between messages the module copies the state out of the arena by its type. The copy is built above the step's allocations with its pointers already relocated, then moved to the arena's base in one `memory.copy`, so memory is one step's work plus the state. A trap leaves the previous state in place. `src/wasm-host.js` (30 lines) is the JS half: it sends a message and returns the reply. It knows no DOM, as `src/host.c` knows no HTTP.
- **The framework.** `framework/ui.pure` gives `in` and `out` their meaning. `in` is one event (`kind TAB arg TAB value`: `init`, the `data-ev` of a clicked button or link, a submitted form, a typed field, a fetch reply under its tag, `url` on back and forward). `out` is the view (sealed `html`) and the effects (`ui.fx`: `fetch`, `go`, `replace`, `after`, `focus`, `title`, `store`). `framework/ui.js` is the DOM shim. It delegates events on the root, patches the page in place keyed by `data-key`, leaves a field alone during IME composition, performs the effects and sends their results back as events. An app is `update`, `view` and a five-line `main` (`examples/ui.pure`, `todo.main`).
- **In a browser:** `node tests/ui-browser.cjs` builds `todo.main` to Wasm and serves it with a stand-in for `POST /todos`. In Chromium 158 it types key by key, presses Add and Enter, waits on the reply, makes a save fail and removes an item. All 10 checks pass: focus and value survive every keystroke's patch, exactly one POST is sent, the button is disabled while saving, and markup typed into the field stays text. One event (step plus patch) costs **0.11 to 0.13 ms** (200 events, sandbox).
- **Size:** `todo.main`'s module with the JSON effects is 14,578 bytes, 5.8 KB gzipped. The shim and the host are 3.0 KB gzipped together as written, 1832 bytes minified and gzipped (esbuild).

Stage 3, server rendering, has landed:

- **How.** The server runs the app's own first step natively. That is the message the shim will send first (`ui.init flags`, with `"init"` and the flags), at the same `now`, starting from the zero state. The server serves the resulting view inside `ui.mount` (`<div id="pure-root" data-wasm data-flags data-now>`) in a page from `ui.doc`, whose one `<script type="module" src="/ui.js">` is the whole boot. The shim then runs that same step in Wasm and gets the same markup, because it is the same code with the same inputs and the back ends agree (`pure wasm-check`). Its patch changes nothing. No model is serialized into the page: the flags are the server data the app starts from (the todo app's saved items, as JSON), and init (`todo.boot`) stays apart from `update`, so the claims about `update` need no JSON parser.
- **What a user sees.** The page works before the module loads: with JavaScript off it shows the items and the form. When the module arrives, no node is added, removed or changed, so focus, the caret and scroll positions survive. Text typed into a field before the module ran is kept and replayed as that field's input event, so the model has it.
- **Checked.** `todo-server-view-is-the-first-step` asserts that the server's markup is byte for byte the view in the module's first `out`. `node tests/ui-browser.cjs` now runs the app under `pure serve` itself (`todo.serve`: the page, the module, `ui.js` and `wasm-host.js` through `framework/assets.pure`, and `POST /todos`), with no Node stand-in server. It has 15 checks, all passing in Chromium 158. Three are new for this stage. The page without JavaScript shows the saved items. A MutationObserver sees no change to the page while the module resumes, apart from the replayed field's `value`, and the server's first `<li>` is the same node afterwards. Text typed while the module download is held back is kept, and Add sends it.
- **Cost.** The server-rendered page serves at 49,700 req/s on one worker (p50 135 us, p99 319 us; `bench/http_load.c`, 8 connections, sandbox). The module grew to 18,281 bytes, 6.9 KB gzipped, because it now reads JSON flags.

Stage 5, Crux screens, has started with the gym's climbs list (`apps/crux/wasm/`):

- **The screen.** `apps/crux/wasm/climbs.pure` is Crux's climbs list in Pure. It has photo tiles as in `ClimbGalleryTile.tsx`: the grade chip in the gym's own grade colours (only `#hex` colours reach the `style` attribute), the sent tick, the name, setter or wall, sends and rating. It also has the sent/not-sent switch, the wall and sort pickers, and search by name or setter. Every change is kept in the address, so a reload or a shared link renders the same list. It reads the JSON Crux's API answers (`gym_by_slug`, `custom_climbs_paginated`), as the React app does. A tile opens the React climb page, so the screen is an island in the React app, as this document recommends.
- **Served beside Crux.** `apps/crux/wasm/serve.pure` wraps the port's `handle`. It renders `/w/gyms/:gym/climbs` on the server by calling the app's `api` in-process for the same viewer, and keeps only the fields the screen reads (`cl.lean`, same JSON shape, a tenth of the bytes). Every other path is Crux as before.
- **Checked.** There are 14 tests of the screen, including "press Sent", "pick a wall", search, the three sorts, "clear filters", the address after a change, filters restored from the address, escaping, and lean flags that boot the same model. There are 5 tests of the page on the demo database: the list as each viewer may see it (another climber's draft is hidden), and the server's markup equal to the module's first view. Two claims about every event are proved, and one wrong claim is refuted: the sent filter and the sort only ever hold one of their known values, whatever an edited address or a button sends. Claims about the shown list itself (sorting, the byte search) come back `unknown`. `node tests/crux-wasm.cjs` runs the whole thing in Chromium on the demo database. It signs in, loads the server-rendered list, resumes it with no DOM change, searches, sorts, logs a send through Crux's API and reloads with filters to see the tick. All 13 checks pass. From page load to resumed takes 91 ms (sandbox).
- **Size and speed.** The module is 32,894 bytes, 11.6 KB gzipped. Measured over 500 climbs, the size of the React list (`node`, step only, no DOM): the lean flags are 111 KB, 7.6 KB gzipped in the page, and init takes 20 ms. A step that renders all 500 tiles (192 KB of markup) takes 3.8 ms. Steps that show fewer tiles take 0.1 to 0.3 ms, and copying the state between steps is inside those figures.
- **Block copies in Wasm.** The Wasm back end now compiles fills as the native one does (`w_fill` in `src/wasm.c`). `(if (< i X) A B)` with X not reading `i` becomes two loops, and a run `(bget s (+ i c) d)` inside `s` becomes one `memory.copy`. So `bytes.concat`, `cat3`, `cat4`, `slice` and `join`, on which `html` is built, copy blocks instead of bytes. This took the 500-tile render from 8.8 to 3.8 ms and init from 31 to 20 ms. wasm-check agrees on the libraries and examples it was run over, and on a file of edge cases: runs partly outside the source, negative and wrapping offsets, and word arrays.

- **The climb page** (`apps/crux/wasm/climb.pure`) followed. It shows the photo, the facts as chips, your sends with Crux's Mark as sent dialog (the date, not after today, and the attempts, checked by the app with Crux's messages), Log repeat and Undo last send, everyone's sends and the comments. Writes go through Crux's API (`send_climb`, `destroy_send`), whose replies are the climb's new JSON. List tiles now open it. There are 11 tests. Two claims are proved: at most one write is in flight, and a send is only ever asked for from the open dialog, for this climb, with at least one attempt. They proved only once the JSON and form parsing moved from `update` to `decode`; with the parsers inside `update`, their summaries gave spurious counterexamples and the answer was `unknown`. `tests/crux-wasm.cjs` now has 19 checks, all passing. They cover opening a climb from the list, the dialog dated today, a refused 0 attempts, the send appearing in the list, the state after a reload, and Undo. The module is 35.5 KB, 13.4 KB gzipped.

- **Gym search** (`apps/crux/wasm/gyms.pure`) is the third screen. Typing waits for a 250 ms pause (an `after` effect per keystroke, counted), then asks Crux's search API. A reply is shown only when no later request is out, so a slow early reply never overwrites a later one. Two claims are proved: a request always asks for what the field says at that moment, and a reply is shown only while no later request is out, labelled with the query asked last. The first attempt at the second claim was refuted with `out` = MIN, where `out - 1` wraps; `out` starts at 0, so the claim now says so. `tests/crux-wasm.cjs` (21 checks) types "elan", gets Élan Boulders (accent-insensitive, from the server), then opens Granite Hall's climbs from the results. The module is 22.1 KB, 8.8 KB gzipped.

- **Posting comments** on the climb page: Crux's comment box ("Share your thoughts on this climb") for signed-in climbers posts through `POST /api/climbs/:id/comments` and then fetches the comments again. `decode` trims the text, so a claim proves that a comment is only ever posted with words in it, for this climb, and the one-write-at-a-time claim still holds with the new requests. A failed post keeps the words and says so. `tests/crux-wasm.cjs` (28 checks) refuses a blank comment, posts one with `<`, `>` and `&` in it and finds it again after a reload. The climb module is now 39.1 KB, 15.0 KB gzipped.
- **Crux's 10 languages.** The screens now use Crux's own words, from the React app's translation files. `apps/crux/wasm/strings.py` reads them and writes `strings.pure`. That file has one sum of keys per screen and one catalog per language that cases over it, so a key missing in any language does not compile. Crux's `%{name}` arguments become `framework/i18n.pure`'s `%N`, its 1_x/n_x pairs become plural templates, and its `<b1>` markup is dropped because each argument arrives as html. Only one string, the Repeat chip, has no Crux key, and its translations are ours. The server picks the language the way the React app does: Crux's `preferred_app_language` cookie, then `Accept-Language`, with `?locale=` to try one. The language goes into the flags, so the server render and the Wasm module agree. Messages set in `update` are codes, and the view turns them into words, so the claims still never touch text; all of them are still proved. Each language also gets a module of its own: `strings.LANG.pure` has the same catalog functions for one language, and the server serves `X.LANG.wasm`. With all 10 languages in one module, the climb page was 65.0 KB (23.7 KB gzipped). With one language it is 45.7 KB (17.1 KB gzipped). The React app downloads about 50 KB gzipped for each language other than English. `tests/crux-wasm.cjs` (30 checks) sets the cookie to French, checks the server-rendered list, then checks the list again after a Wasm event. Modules for French, one language each: list 13.4 KB, climb page 17.1 KB, gym search 9.3 KB and gym page 10.9 KB gzipped.
- **The gym page** (`apps/crux/wasm/gym.pure`) completes a climber's path in Pure: gym search, gym page, climbs list, climb page, a send. Follow is shown at once and put back if Crux refuses. Three claims are proved: one write at a time and only when signed in, the request asks for what the button now shows, and a refusal puts the button back as it was. The activity feed's JSON is read by the view. `tests/crux-wasm.cjs` (25 checks) reaches the page from the list's back arrow, follows, reloads (Crux saved it) and unfollows. The module is 23.3 KB, 9.2 KB gzipped.

- **Stage 4: hot reload in the browser.** `pure wasm FILES -o OUT --step E --watch` builds the module, then builds it again on every save. Each build runs in a fresh child, and a save that does not load reports its error while the last good module stays. The module is written beside the old one and renamed over it. `pure serve --reload --files` now looks at its file directories again, so the new module is served under a new ETag, and the server's own Pure code reloads as before. A page mounted with `ui.mount-hot` makes `ui.js` ask for the module's ETag every 300 ms. When the ETag changes, `ui.js` loads the new module and replays every message the page has received, each with its original time, from `init` on. The new module then holds the state the old one would have had under the new code, and the page is patched in place. Because steps are pure functions of the state, the message and `now`, the replay is exact. It needs no state format shared between the two builds, so adding a field to the model is fine. Effects of the replay are dropped, because they already happened and their replies are in the log. If the new code traps on a logged message, the old module keeps running. Past 5000 messages, a new module reloads the page instead. `node tests/ui-hot.cjs` (10 checks) tests this on the todo example. It adds an item, types a draft, then saves a new view and a new model field. The page shows the new view with the same items, the draft, the focus and the caret, without a page load, 470 ms after the save, with 300 ms of that spent polling. A save that does not build leaves the page working, the fix arrives after it, and a fresh load is rendered by the reloaded server. Two bugs came up and were fixed. First, the server's reload refused a record change (`(with T ...)` and `(zero T)` had been expanded with the old record). Second, assets served unfingerprinted `.wasm` with an hour of caching, so after a deploy a browser could run an old module against a newly rendered page. It is now `no-cache`, like JS.

- **Floats in Wasm.** The `float` type now compiles to WebAssembly, with the same bits as natively. A float travels as its IEEE bits in the i64, as natively. The exact operations are helpers on Wasm's own `f64` instructions: `f+ f- f* f/`, `fsqrt`, `ffloor`, `fceil`, `ftrunc`, the compares and `int->f`. `fmin` and `fmax` ignore a NaN operand. `fround` rounds half away from zero (Wasm's `nearest` rounds to even), from `trunc` and the exact difference. `f->int` saturates and gives 0 for NaN without the non-trapping conversion proposal. Every NaN result is the one canonical NaN, natively too: x86-64 gives `0xFFF8…` for `0/0`, ARM64 and most Wasm engines `0x7FF8…`, so `f->bits` used to tell the machines apart. The rest (`fsin fcos ftan fatan fatan2 fexp flog fpow` and the decimal text conversions `f->bytes`, `bytes->f`) are written in Pure in `lib/fm.pure`, a line-by-line port of `src/float.c` (fdlibm) and of the C's correctly rounded decimal conversions, using exact big integers. `pure wasm` loads that file when a module reaches one of them. Its tests compare each definition with the C primitive bit for bit natively (1.2M inputs agreed while it was written, including random bit patterns: NaNs, subnormals, infinities, every exponent, and 137 exact halfway decimals). wasm-check then compares Wasm against native: on 30,000 random bit patterns through all eight functions and 2,000 round trips through text, every result agrees. `lib/float.pure` went from 8 traps to 31 of 31 tests agreeing. Size: a module with every float function is 6.9 KB larger gzipped, and sin and cos alone add 1.7 KB. Printing a float with an extreme exponent costs up to 0.4 ms natively (exact digits of `M·5^1074`), while an everyday value such as a price takes about 5 µs.
- **Compression in Wasm.** `deflate`, `inflate` and `crc32` now run in the browser. They are written in Pure in `lib/zl.pure`, a step-by-step port of `src/deflate.c`, which `pure wasm` loads when a module reaches one of them, as it does `lib/fm.pure`. The results are the same bytes, and for `inflate` also the same statuses and end offsets, on corrupt and truncated input too. Natively, its tests compare it with the C on every level, on text, mixed and random data, on exactly 16,384 symbols (an empty last block), on 400 small inputs, and on 600 damaged streams. wasm-check then compares Wasm with native: `lib/zip.pure` went from 18 traps to 47 of 47 tests agreeing, and `lib/zl.pure` agrees 9 of 9. In node on the sandbox, 300 KB of mixed text takes 112 ms to deflate at level 6 and 42 ms to inflate, against about 30 ms for both in C. A module that only inflates is 4.9 KB gzipped, and one that only deflates is 8.0 KB. Inflate allocates about 150 bytes of arena per output byte, which is freed at the end of each message. Writing it found a compiler gap: a record accumulator whose block was written only through an inner loop (`(new R (for j ... (. R f acc) ...) ...)`) was copied every step, because the owner search only looked for `set` calls. Now that inner loop takes the block over, as it already did for plain arrays, and the copy, which made inflating quadratic in the number of matches, is gone. Modules (`(module P)`) need nothing in Wasm, since they are a text rewrite before parsing. A test module agrees. What still traps in Wasm is the database, blobs and keyed crypto, which are server-only by design.

- **Differential fuzzing.** `tools/wasmfuzz.py` (`make wasm-fuzz`) writes random Pure files, well typed and terminating by construction, and runs `pure wasm-check` on each. Every length is masked small and every loop has a constant bound. The programs reach every form the Wasm back end compiles: int primitives at edge values (MIN, -1, 0, shifts of 63 and 64, division by zero), short-circuit and/or, let, if, for/while loops whose accumulator native code updates in place, fills that compile to block copies, records with new/with/field reads, sums with make/case, calls, the float primitives at NaN, infinities, -0.0 and subnormals, and float text. 80,000 random tests in 2,000 files agree. The run takes about 25 s on the sandbox. Breaking Wasm's `MIN/-1` division made 23 of 8,000 tests differ. The fuzzer found one bug, which was native, not Wasm: `bytes->f` read its text as a C string, so `"1e400"` followed by NUL bytes parsed as infinity instead of giving the default. A NUL now makes the text not a number, as in Wasm.

- **Forms.** `framework/form.pure` gives a front end typed fields: text, email, password, multi-line, whole numbers with a range, and checkboxes. Each can be required, have a length in code points, and carry a hint. The specs are a static array and the app's model holds a `form.state` with the values, the fields left, and whether a submit was tried or is in flight. Validation returns error codes, so `update` decides on ints. The view turns codes into messages, English by default or the app's own words. Errors stay hidden while someone types into a fresh field. They show once the field is left (`data-blur`, a new `focusout` hook in `ui.js`) or a submit was tried. Each error is tied to its field by `aria-invalid` and `aria-describedby`, and a failed submit focuses the first invalid field. `form.post` sends the values as JSON, with whole numbers as numbers, an empty number as `null` and boxes as booleans. Proved in `framework/form.pure`: nothing invalid is ever sent (8 ms), one submit at a time, the button is disabled while sending, and typing never shows an error in a field not yet left (1 s). `wrong-form-always-sends` is refuted. `form.bad` is made opaque to claims by a summary with post `1`. Without it, "nothing invalid is ever sent" came back `unknown` after 52 s, because the solver re-read the email and number parsers on both sides. The server checks a post with the same specs: `form.read specs body` turns the posted JSON back into the values the page held, `form.codes specs values` gives each field's code by the same `form.error`, and `form.refuse codes` answers `422 {"errors":[...]}`. The server may add codes only it can know, such as an address already taken. On the page, `form.decode` turns that 422 into a `refused` event, and `form.update` keeps the codes in `form.state`'s `server` field. They show by their fields like the page's own errors, and focus goes to the first refused field. Typing into a field clears its server code. Tests in `framework/form.pure` check that what the page posts reads back to the same values and that the server refuses what the page would. `examples/signup.pure` is a sign-up screen on it, with its own message for a bad email, a server that validates with the same specs and adds code 8 for a taken address, and a thank-you. It proves `su-posts-only-valid`. `node tests/form-browser.cjs` runs it in Chromium (15 checks): no error while typing, an error and `aria-invalid` after Tab, a bad submit focusing Name and posting nothing, the button disabled while sending, the taken address shown on the email field with focus there, a hand-made bad post refused with the page's own codes, then the thank-you.

- **Routing between screens.** `framework/nav.pure` moves between screens inside one front end. Links are real `<a href>` elements (`nav.link`, `nav.a`), so they work before the module loads and are what crawlers see. A plain click becomes event `nav` and `nav.go` pushes the address; the shim then sends `url`, as back and forward do. `ui.js` now leaves ctrl-, cmd-, shift- and middle-clicks, `target=_blank` and `download` links to the browser, and scrolls to the top on a push. `nav.arrive` sets the tab's title and focuses the new screen's heading (`nav.heading`, an `<h1 tabindex=-1>`), so a screen reader announces it as it would a page load. `nav.match`, `nav.seg`, `nav.id` and `nav.query` read paths with `framework/route.pure`'s patterns. An app parses the path into its own route sum in `decode`, so `update` decides on parsed routes. Each screen's state stays in the model, so moving away and back loses nothing. The server renders any path by the same first step (the flags carry the path), so a deep link or a reload shows the right screen with the right status. `examples/screens.pure` has a list of notes with a filter, a page per note, an about page and a not-found page (28.9 KB module, 10.5 KB gzipped). Proved: moving never changes the filter, and arriving shows exactly the route; `wrong-sc-click-shows-the-note` is refuted, because a click only pushes the address. A test checks that every note link parses back to its note, for ids 0 to 1999. `node tests/nav-browser.cjs` (10 checks): deep link and 404 without JavaScript, a click changes the address without a page load and focuses the heading, back keeps the filter, forward, and a ctrl-click opens a new tab and leaves the page alone.

- **Accessibility checks.** `view.a11y` (the first problem) and `view.problems` (all, one per line) check a view tree. They catch a button or link with no accessible name, an image with no alt text, and a field with no label. They also catch a duplicate id, and an `aria-describedby`, `aria-labelledby` or `<label for>` that names a missing id. An element with an event that a keyboard cannot reach is caught too: a clickable `div` should be a button or a link. So are a link with an event but no `href`, a positive `tabindex`, a second `h1` on a screen, and a heading that skips a level. The todo, sign-up and notes examples have a test that their screens have no problems. The checks are tests, not claims: they loop over the whole tree, which the prover cannot follow after an update step (see the rendered-page row above).

- **Bundle size.** `pure wasm ... --sizes` prints where a module's code bytes go: totals per name prefix, then the 20 largest functions. `--gzip` writes `OUT.gz` beside the module with the in-tree deflate: 11,139 bytes for the sign-up module, where zlib -9 gives 11,126. `framework/assets.pure` then serves it to any browser that accepts gzip, and `tests/nav-browser.cjs` checks that the module arrives with `content-encoding: gzip`. Without `--gzip`, a stale `OUT.gz` is removed, because assets would keep serving the old module. The view tree had made modules bigger, mostly by copying `view.node` records (11 fields) in every setter. Two fixes:
  - The Wasm back end now compiles a `(with R r ...)` that keeps 3 or more fields as one `memory.copy` of the block plus stores of the replaced fields, instead of a load and a store per field. It is checked by `wasm-check` on the view, form, todo, sign-up and notes files (0 differ). `tools/wasmfuzz.py`'s record now has 4 fields, so the fuzzer reaches this path: 3,200 tests agree, and a mutation that drops one replaced field is caught.
  - `framework/view.pure` builds the empty node in one function (`view.z`) instead of inline at 18 places.

  | Module | Before (raw / gz) | After (raw / gz) |
  |---|---|---|
  | todo (`examples/ui.pure`) | 25,571 / 9,175 | 23,742 / 8,633 |
  | sign-up (`examples/signup.pure`) | 31,562 / 11,799 | 27,829 / 10,487 |
  | notes (`examples/screens.pure`) | 28,897 / 10,486 | 25,909 / 9,401 |

  The todo module was 6.9 KB gzipped before the view tree. The tree, with its accessibility attributes, costs about 1.7 KB of that. Preact's todo is 5.8 KB and React's 69.1 KB.

  A second round shrank the generated code itself. Every function still means what it did, and the round is checked by `wasm-check` (0 differ on todo, zip, float, json and zl), 1,600 fuzzed tests and the five browser suites:
  - A helper is emitted only when some function calls it, and otherwise as `unreachable`. The merge sorts and the 27 float helpers were in every module.
  - Creating an array, bytes or a record is one helper call instead of about 40 bytes inline (clamp, the 4 GB check, the size, the length store).
  - A record's block is allocated first and each field is stored as it is computed, without temporaries. Blocks never move, so a field that allocates only lands after its record.
  - Outside loops, a `get`/`bget` whose default is a constant or a local calls a shared helper. Inside `for`/`while` bodies it stays inline. With the call everywhere, deflating 300 KB took 50% longer in node; with this split, the times are within noise of before.
  - A condition is computed as an i32: `x == 0` is `eqz`, `and`/`or` stay i32, and a value is tested with `eqz; eqz` instead of a compare with 0.
  - `local.set x` followed by `local.get x` is `local.tee x`.

  | Module | Before (raw / gz) | After (raw / gz) |
  |---|---|---|
  | todo (`examples/ui.pure`) | 23,742 / 8,633 | 17,704 / 7,268 |
  | sign-up (`examples/signup.pure`) | 27,829 / 10,487 | 21,665 / 9,090 |
  | notes (`examples/screens.pure`) | 25,909 / 9,401 | 19,288 / 7,870 |

  The todo module is now 0.4 KB above where it was before the view tree, so the tree's cost is mostly won back. It is still 1.5 KB above Preact's whole todo (5.8 KB), and `framework/ui.js` adds 4.0 KB gzipped as served (2.4 KB if minified). What is left is code: `bytes` (4.5 KB raw), `json` (3.4 KB, the effects' JSON and replies) and `view` (2.9 KB). Two steps would close the gap: effects sent to the shim in a flat encoding, so no JSON writer ships, and a minified shim. The time per event in Chromium is unchanged (0.22 ms over 200 events, which varies by ±0.1 ms from run to run).

  Then both of those steps were taken:
  - **Effects without JSON.** `ui.out` now sends each effect as `K:` and its K strings, each `N:` and its N bytes, after the view's `N:` markup. Length prefixes need no escaping, so a module whose app writes no JSON itself ships no JSON writer. `framework/ui.js` reads the message by bytes. `ui.fx-of` still gives tests the effects as JSON, so their expectations stay readable. Gzipped, todo went from 7,268 to 7,180 bytes, notes from 7,870 to 7,344, and sign-up from 9,090 to 9,022. The todo app builds a JSON body for its POST and reads JSON flags, so most of `json` (3.0 KB raw) stays. That cost is the app's: Preact gets `JSON` from the browser for free.
  - **A minified shim.** `tools/jsmin.py` (in-tree, no dependencies) drops comments, indentation and needless spaces. It keeps line breaks, so semicolon insertion is unchanged, and it refuses regular-expression and template literals rather than guess. It writes `framework/ui.min.js` and `framework/wasm-host.min.js`, which are generated and never edited. The browser tests serve them, and `tests/ui-browser.cjs` fails if they are stale. Gzipped, the shim and host went from 4,944 to 3,132 bytes. esbuild, which also renames locals, gets the shim to 2,457 bytes.

  So the todo page now downloads 10.3 KB gzipped: a 7.2 KB module plus a 3.1 KB shim. Preact's todo is 5.8 KB and React's 69.1 KB. The rest of the gap is code the app and framework write in Pure where a JS app uses the browser's own (JSON, number formatting, string building). A shim that offered those as effects would make the proofs depend on JavaScript, so it is not done.

The Crux port is paused. The next front-end work is the framework and proofs for UIs.

## The short answer

- **Yes, front-end behaviour becomes testable like the rest of Pure.** "Type ' milk ', press Add → the list shows `milk`, the field is cleared, the Add button is disabled and exactly one POST goes out with body `milk`" is an ordinary `(test ...)` in `examples/ui.pure`. It needs no browser, no DOM and no mock, and it runs in microseconds. Test selection works unchanged. In `pure session`, an edit to the event decoder reran 1 of 71 tests and an edit to the view's attribute helper reran 4 of 71, and the full rerun agreed both times. Claims about *every* event in *every* state prove in milliseconds. One example is "at most one save is in flight", which by induction holds for every sequence of presses.
- **Most of the front end can be pure, but not all of it.** State, transitions, validation, routing, request building, response handling and the markup are all pure. What stays in JavaScript is a fixed shim: about 1 KB gzipped in the sketch below, the same for every app. It delivers events, applies the new markup to the page and performs effects (fetch, timers, storage, navigation). Other things live in the browser and are never values: focus, text input and IME, the caret, scrolling, animation, accessibility semantics as the browser computes them, and third-party widgets. They are tested by a small number of browser tests of the shim, written once and not once per app.
- **Compatibility: about as good as any modern JavaScript build, and not 99.9%.** caniuse puts WebAssembly at 97.35% of all users and ES modules at 97.33%. ES modules are what a default Vite or React build already requires. The 2.65% gap is almost entirely browsers that caniuse does not track, not browsers known to lack Wasm: among tracked browsers Wasm reaches 99.8%. No client-side approach can show a measured 99.9%. The way to serve the remainder is that Pure renders the same `view` on the server, so pages and forms still work when the Wasm never runs. iOS Lockdown Mode disables WebAssembly entirely, and that is the one notable group of modern devices that needs this fallback.
- **Bytes: much smaller than React for small and medium apps. For a Crux-sized app it is unknown.** The same todo app is 69.1 KB gzipped with React 19.3 and 5.8 KB with Preact. In Pure it is an estimated 7 to 8 KB (6.9 KB of gzipped machine code plus a 1.0 KB shim). Pure ships no runtime (no garbage collector, no allocator beyond a bump pointer, no virtual DOM library), so it behaves more like Elm (10 KB in the standard benchmark) than like Rust Wasm frameworks (40 to 115 KB). For large apps the app's own code dominates. Pure's code generator does not optimise for size, and its code density on a 200k-line app has not been measured.
- **Recommendation: build it, in stages, as a separate framework layer.** The pure core is cheap and already works. The real costs are a third code generator (Wasm) that must match the other two exactly, a JS shim with its own browser test suite, and two prover gaps (below). Use it for new screens and islands. Do not port Crux's 210k-line React app wholesale.

## The architecture

A front end is three pure functions and one record that the runtime keeps between calls, the same shape as `pure run` programs (`docs/programs.md`):

```
update : (model, event) -> (model', effects)     every state change, every request, as values
view   : model -> html                           the same sealed html as server pages (framework/html.pure)
decode : (kind, arg, text) -> event              what the shim saw, as a typed event
```

The shim delegates `click`, `submit` and `input` on the app's root element. It reads `data-ev`, `data-arg` and the field's value, and calls the Wasm module once per event. The module runs `decode`, `update` and `view` and returns one buffer: the new markup and the effects. The shim applies the markup to the page in place and performs the effects. A result, such as a fetch reply or a timer firing, comes back as another event. The model stays in Wasm memory between events. It is copied out of the per-call arena by type, exactly as `src/cli.c` does between steps, so there is still no GC and every call starts with an empty arena.

`examples/ui.pure` is this architecture with the browser left out:

```
(rec todo.model (items (arr bytes)) (draft bytes) (saving int) (note bytes))
(sum todo.event (ignore) (typed (text bytes)) (add) (remove (i int)) (saved (ok int)))
(sum todo.fx (none) (post (url bytes) (body bytes)))
(def todo.update ((m todo.model) (e todo.event)) todo.step ...)
(def todo.view ((m todo.model)) html ...)
```

Because the view is `framework/html.pure`'s sealed `html`, the front end inherits its guarantees. Text is escaped by construction, there are no `on*` attributes, and there are no `javascript:` URLs. So a front end written this way cannot produce an XSS sink, and `todo-text-is-escaped` checks it on a hostile item.

## How much can be pure, and which guarantees carry over

| Guarantee | Carries over? | Evidence |
|---|---|---|
| Tests of behaviour ("press X → Y") | **Yes, unchanged.** A test folds a list of events over `todo.init` and inspects the model, the rendered markup and the effects. | 8 `todo-*` tests in `examples/ui.pure`, all passing (`pure test lib/bytes.pure framework/http.pure framework/html.pure examples/ui.pure`: 71 tests in 18 ms) |
| Exact test selection | **Yes, unchanged.** These are ordinary definitions, traced like any other. | `pure session` with two edits: `todo.decode` reran 1 of 71 tests, `todo.ev` (an attribute helper used by the view) reran 4 of 71 (the four tests that render); "full rerun agrees" on both |
| Proofs about state transitions | **Yes**, for every event in every state, so (by induction from `todo.init`) for every sequence of presses. | `todo-saving-is-a-flag` (291 ms), `todo-one-save-at-a-time` (4 ms), `todo-post-is-the-new-item` (90 ms), all proved; `wrong-todo-add-always-posts` refuted with a model confirmed on the machine |
| Proofs about the rendered page | **Yes, over the view tree.** The view is a flat array of nodes (`framework/view.pure`), rendered to the same sealed `html`. "While saving, the Add button is disabled" (after any event in any model), "the field shows exactly what was typed" and "when idle, Add is enabled" are proved; a wrong claim is refuted. The same claims also hold over the whole page after an update: every node with the button's id, lists included (`view.nth` with a free position). Searching rendered bytes came back `unknown` (23 s and 48 s). | `todo-saving-disables-add` 0.12 s, `todo-page-saving-disables-add` 0.33 s, `todo-field-shows-draft`, `todo-idle-enables-add`, `wrong-todo-add-never-disabled` in `examples/ui.pure` |
| Hot reload | **Yes, in design.** Pure already relinks an edit with one store into the slot table. In Wasm the slot table is a `funcref` table: an edited definition is a small module that imports the shared memory and table, and `table.set` puts it in the slot. The model lives in linear memory, so it survives the edit. `pure serve --reload` would push the module over the existing WebSocket. | not built; it rests on the same invariant (codegen of a definition depends only on its body) that makes native reload work |
| Content-addressed caching | **Yes, and it is new for front ends.** Definitions are Merkle-hashed, so a deploy could ship code grouped by hash, and a browser would re-download only the groups an edit touched. | not built |

### What the prover lacks for front ends

Two gaps showed up immediately, and both are core work, not framework work.

1. **A claim could not take an `(arr bytes)` parameter. Done:** claims now range over whole models, lists of strings and records included (`src/smt.c`, `smt_canon_term`). The todo example's claims now take `(m todo.model)` instead of a model built from scalars and copies of one item. Two new claims read the items and are proved. `todo-items-kept` says that no event but remove changes or drops an item, in 117 ms. `todo-remove-drops-one` says that remove i takes out item i and shifts the rest up by one, in 14 ms. The old claims prove over the free model in 10 to 114 ms. With a broken `todo.drop`, the second claim is not proved: it comes back `unknown` rather than refuted, so it stays sound.
2. **Claims about the page should not search bytes. Done:** `framework/view.pure` makes a view a flat array of `view.node` records in pre-order, each with its depth, tag, id, event, key, accessible label, value, `disabled` flag and other attributes. Pure has no recursive types, so the depth stands in for the parent link. `view.el` nests children one level deeper, `view.cat` joins siblings, `view.flat` joins a list's rows, and `view.html` renders the array to the same sealed `html` (escaping by construction, no `on*` attributes) with one loop and a stack of open tags. A claim reads a field: `(. view.node disabled (view.at (todo.form m) "add"))`. Screens are built from parts (`todo.form`, `todo.list`, `todo.tree`), so a claim about the form reads the form alone. A claim over the whole page proves when the model is free (`when idle, Add is enabled` over `todo.tree`, 0.2 s) but comes back `unknown` after an update step (120 s), because the search must step past the list. The claims first took 26 s each: inferring invariants of `view.find`'s index-of loop asked the solver to decide byte comparisons over free node arrays. `src/smt.c` now checks the invariant templates of a loop body `(if C A B)` whose test does not read the accumulator with C as a free boolean. A template that holds for both branches whatever C is holds for the real C, so this is sound, and it infers the same invariants. The claims now take 0.1 to 0.3 s; `ints-index-of-finds` and `bytes-find-matches` are still proved.
3. **Claims about the whole page after an update. Done:** the claim takes a free position `k` and speaks of every node instead of searching for one: "while saving, every node with id `add` is disabled" is `(view.is (view.nth (todo.tree m2) k) "add")` implies `disabled`. Nothing loops in the claim, so the list's length does not matter. The rows' nodes are elements of an array whose index comes from an abstracted loop, and the solver only needs to see that no row node can have that id. On the whole todo page after any event, `todo-page-saving-disables-add` proves in 0.33 s, `todo-page-field-shows-draft` in 5 ms, and `todo-page-one-add` (no two nodes share the id, so no row can take the button's) in 4 ms. On the signup page after any form event, `su-page-sending-disables-submit` proves in 3.9 s, with the form's fields, errors and status line around the button. The same claim through `view.at` (a search) was still `unknown` after 300 s. A false claim of this shape used to be refuted only by random sampling, after the solvers spent 2 to 3 minutes saying `unknown`. `pure prove` now runs up to 200 random inputs on the compiled claim first (1 s at most), and only then asks the solvers. `wrong-todo-page-add-enabled` is refuted at sample 9 in under 0.1 s. On `examples/ui.pure` every verdict is the same as before, and the total time is within the noise of its slowest proof. Existence claims ("some node is a heading") need a witness position from the code: name it with `view.find` in a test, or prove the claim on the part that holds the node.

## What must stay in JavaScript, and how it is tested

| Concern | Where it lives | How it is tested |
|---|---|---|
| Event delivery, applying markup, running effects | The shim (sketch below: 1,810 bytes minified, **973 bytes gzipped**) | Browser tests (Playwright) of the shim itself, once per shim version. The shim is a fixed dependency, keyed by its hash like a definition, so app edits never select them |
| `fetch`, timers, `localStorage`, history and URL, clipboard, file pickers, notifications, geolocation | Effects: values in `update`'s result that the shim performs, with results coming back as events. This is how `pure run` already treats files and processes | The app's side by Pure tests (an effect is a value, a reply is an event). The shim's side by its browser tests |
| Text input and IME composition | The browser. The shim ignores `input` while `isComposing` and sends the value at `compositionend`; it never overwrites the value of the focused field | Shim browser tests with composition events (CJK and dead keys); this is where frameworks most often break |
| Focus, caret, selection, scroll position | The browser, preserved because the shim patches nodes in place (it never replaces a node that survives). Moving focus on purpose is an effect (`focus #id`) | Shim browser tests |
| Animation | CSS transitions and animations keyed on classes the view sets; the Web Animations API as an effect if needed | Visual or end-to-end tests where it matters; not provable |
| Accessibility | Semantic markup from `view` (labels, `role`, `aria-*`), which Pure tests and could prove once views are structured ("every input has a label"). What the browser builds from it (the accessibility tree, focus order, screen-reader output) is outside Pure | axe-core in a small set of browser tests per app; manual screen-reader passes for key flows |
| Third-party widgets (Stripe Elements, maps, video players, rich-text editors) | Custom elements the view places; they talk to the app only through events and effects, like any other foreign code | Their own tests; the app sees them as a source of events |

The honest limit: a browser test suite never goes away. It shrinks to the shim, plus a handful of end-to-end tests per app that check the wiring. That is the part of a React app's tests that was already slow and flaky. Everything that decides what happens moves into Pure tests.

### The shim, sketched

This sketch is about 60 lines, ESM, measured with esbuild 0.28 and `gzip -9`. It has not been run, because there is no Wasm module to load yet. A real one adds more effect kinds, `data-key` handling for lists, and navigation.

```js
const enc = new TextEncoder(), dec = new TextDecoder();
export async function start(root, url) {
  const { instance } = await WebAssembly.instantiateStreaming(fetch(url), {});
  const w = instance.exports, mem = () => new Uint8Array(w.memory.buffer);
  const put = s => { const b = enc.encode(s), p = w.alloc(b.length); mem().set(b, p); return [p, b.length]; };
  const get = (p, n) => dec.decode(mem().subarray(p, p + n));
  function send(kind, arg, text) {
    const [kp, kn] = put(kind), [tp, tn] = put(text || "");
    const o = new Int32Array(w.memory.buffer, w.step(kp, kn, arg | 0, tp, tn), 5);
    morph(root, get(o[0], o[1]));
    if (o[2] === 1) effect(get(o[3], o[4]));
  }
  function effect(req) {
    const [u, body] = req.split("\n");
    fetch(u, { method: "POST", body }).then(r => send("saved", r.ok ? 1 : 0), () => send("saved", 0));
  }
  const ev = (e, type) => {
    const t = e.target.closest("[data-ev]"); if (!t || !root.contains(t)) return;
    if (type === "submit") e.preventDefault();
    if ((type === "click") !== (t.tagName === "BUTTON" && t.type !== "submit")) return;
    if (type === "input" && e.isComposing) return;          // IME: wait for compositionend
    send(t.dataset.ev, +(t.dataset.arg || 0), t.value);
  };
  for (const type of ["click", "submit", "input"]) root.addEventListener(type, e => ev(e, type));
  root.addEventListener("compositionend", e => ev(e, "input"));
}
// morph(root, html): parse into a <template>, walk old and new children in step, patch text and
// attributes in place, keep the focused field's value; replace only nodes whose tag or data-key differ.
```

## Compatibility

Figures are from caniuse's data file as of 2026-12-12 (StatCounter, November 2026), computed per feature over every tracked browser version (`fulldata-json/data-2.0.json` in `Fyrd/caniuse`). They are shares of *all* users, and caniuse tracks 97.54% of usage.

| Feature | All users | Tracked browsers that lack it | First versions |
|---|---:|---|---|
| WebAssembly (MVP) | **97.35%** | IE 11 (0.165%) | Chrome 57, Firefox 52, Safari/iOS 11 (2017), Samsung 7.2 |
| ES modules (what Vite/React builds target) | 97.33% | IE 11 | |
| Wasm bulk memory (`memory.copy`/`fill`) | 97.12% | IE 11, QQ 14.9 (0.10%), iOS 12, old Safari/Chrome | Chrome 75, Firefox 79, Safari/iOS 15 (2021) |
| Wasm multi-value, reference types | 97.16%, 97.07% | as above | Safari 13.1 / 15 |
| WasmGC, tail calls | not in caniuse | | Chrome 119, Firefox 120, Safari 18.2 (late 2024) (webassembly.org `features.json`) |
| JS string builtins | not in caniuse | | Chrome 130, Firefox 134, Safari 26.2 |

What this means:

- **Wasm reaches the same users as a modern JS build.** The difference between Wasm (97.35%) and ES modules (97.33%) is noise. A Pure front end that targets the Wasm MVP plus bulk memory loses about 0.2 percentage points relative to a React build, mostly iOS 12–14 and QQ Browser. Bulk memory is worth it, because block copies are most of what `bytes` code does. Pure needs no GC, so WasmGC, which only Safari 18.2 and later have, is not required. That is a real advantage over Kotlin, Dart and Java on Wasm.
- **99.9% is not measurable, and no client-side approach gets there.** The untracked 2.46% is a long tail (in-app browsers, regional browsers, bots) that caniuse does not break down. Opera Mini (no Wasm, no real JS) and KaiOS 2.5 (Wasm off by default) are in it.
- **Modern devices that refuse Wasm:** iOS and macOS **Lockdown Mode** disables WebAssembly (and the JS JIT). A WebKit bug report says that since iOS 17.4 a per-site exception no longer re-enables it. Edge's enhanced security mode runs Wasm in an interpreter (slower, not broken) on 64-bit systems and does not support it on 32-bit systems.
- **Old Android:** the stock Android Browser up to 4.4.4 has no Wasm. Chrome on Android, which auto-updates and has had Wasm since 57, covers the rest. **Old iOS:** iOS 11 and later run the MVP; bulk memory needs iOS 15.
- **The fallback is free, and it is the right answer for the last percent.** `view` is ordinary Pure, so the server renders the same markup natively (`pure serve`). Forms keep `action`/`method` and links keep `href`, and they work without the Wasm. The module enhances the page when it loads. Users without Wasm get server round trips instead of in-page updates, which is how every Pure page works today.

## Download size

Measured in the sandbox on 2026-12-14. The same todo app (input, Add button disabled while saving, list with remove buttons, one POST) is written three ways:

| Build | Minified | Gzipped (`-9`) |
|---|---:|---:|
| React 19.3.1 + react-dom/client (esbuild 0.28, production) | 223,342 B | **69,123 B** |
| Preact 11.3.0 with hooks (same app) | 13,562 B | 5,821 B |
| Pure, estimate: x86-64 code of the 48 definitions reachable from `todo.update`/`view`/`decode` | 29,922 B | 6,935 B |
| Pure shim (sketch above) | 1,810 B | 973 B |
| **Pure total, estimated** | ~26–32 KB | **~7–8 KB** |

How the Pure number was estimated: `pure disasm` on every definition reachable from the roots, including the `bytes.*` and `html.*` helpers, with string literals inside the code. Wasm code density was measured against x86-64 on `bench/kernels.c` with clang 18 (`-O2`, no inlining, as Pure does). The Wasm code section was 1,353 bytes against 1,706 bytes of x86-64 `.text` (0.79×). Applied to Pure's x86-64 output that gives 24 to 30 KB raw, so 6 to 7 KB gzipped plus the shim. This is an estimate until a Wasm back end exists.

The standard benchmark app (js-framework-benchmark, keyed, results file as of 2026-12-14, compressed size of everything the page loads) shows the landscape:

| Framework | KB compressed | Language |
|---|---:|---|
| Solid 1.9 | 4.5 | JS |
| Preact 11 (hooks) | 5.9 | JS |
| Svelte 5.42 | 9.7 | JS |
| Elm 0.19.1 | 10.4 | Elm → JS |
| Dominator 0.5 | 40.1 | Rust → Wasm |
| Sycamore 0.9 | 47.2 | Rust → Wasm |
| Leptos 0.7 | 48.8 | Rust → Wasm |
| React 19.2 (hooks) | 51.4 | JS |
| Yew 0.23 | 56.8 | Rust → Wasm |
| Dioxus 0.7 | 114.9 | Rust → Wasm |
| Blazor 11 (AOT) | 2,951.8 | C# → Wasm |

Wasm is not small by itself: Rust frameworks land at React's size because they ship Rust's allocator, formatting and panic machinery, and Blazor ships a .NET runtime. Pure has none of that. Values live in a bump arena that is reset per call, and there is no GC and no exception machinery, so its weight is its own code, like Elm's.

**For a large app** the framework stops mattering and the app's code is the download. The median mobile page loaded 558 KB of JavaScript in 2024 (HTTP Archive Web Almanac). That is the comparison for Crux-sized front ends. Pure's code generator emits fast code, not small code: `html.esc` alone is 1,747 bytes of x86-64. A front end will want a size-tuned Wasm back end (shared helpers instead of block-copy versioning in cold code) and `wasm-opt`-style passes. How Pure's bytes per feature compare with minified TypeScript at 200k lines is the biggest open number, and the first thing to measure once a back end exists. Content addressing gives a lever no JS bundler has: a deploy changes only the hashes it touched, so returning visitors re-download only those.

## Performance across the Wasm/JS boundary

The boundary is not the bottleneck it was. Since 2018, calls between JS and Wasm cost about as much as non-inlined JS calls (Firefox: 100M JS→Wasm calls from 5.5 s down to 0.45 s). In js-framework-benchmark (Chrome, ms, median), Wasm frameworks that touch the DOM through JS bindings sit level with React or ahead of it:

| ms | vanilla JS | Solid | React 19.2 | Leptos 0.7 | Dioxus 0.7 | Elm |
|---|---:|---:|---:|---:|---:|---:|
| create 1,000 rows | 20.0 | 21.1 | 24.6 | 24.8 | 23.4 | 26.8 |
| swap rows | 10.9 | 12.3 | 87.4 | 12.2 | 14.3 | 14.6 |
| create 10,000 rows | 203.8 | 220.8 | 341.6 | 261.9 | 259.3 | 244.6 |
| select row | 2.4 | 3.1 | 5.5 | 3.0 | 3.0 | 6.3 |

Most of each number is the browser's layout and paint (18 of the 20 to 25 ms in "create 1,000 rows" for every framework), and that is the same whoever drives the DOM.

The Pure design crosses the boundary once per event in each direction, with one buffer each way. That is cheaper than frameworks that call into JS for every DOM operation. Its real cost is elsewhere. Rendering the whole view to a string and parsing it in the shim is O(page) per event, like htmx with idiomorph, and fine-grained frameworks are O(change). For forms and typical screens that is a few milliseconds. For a 10,000-row table updated on every keystroke it is not. The fix is the structured view above: Pure diffs the old and new node arrays (a loop, no recursion needed) and returns a patch list, so the shim touches only what changed. Pure's arena also means there are no GC pauses in the app's code. Wasm compiles at tens of MB/s with V8's Liftoff, lazily per function, so a module of tens of KB costs nothing noticeable at startup.

## Server rendering and hydration

This is where the design is strongest. The same `view` definition runs natively on the server and as Wasm in the browser. They are the same definition with the same Merkle hash, so a hydration mismatch (server and client rendering different markup) is ruled out by construction. That holds as long as the back ends agree, and keeping them in agreement is already an invariant: the SMT encoding must match the generated machine code, and the Wasm back end joins that rule.

There is nothing to hydrate in React's sense. As built (Status, stage 3), the server embeds the flags the app starts from and the markup of its first step, and the module re-runs that one step. The shim attaches its delegated listeners and the module reads the model, with no re-render. The module can even load on first interaction or when the browser is idle, because until then links and forms work as server round trips. This is "resumability" (Qwik's term), and Pure gets it because the model is plain data and the view is a function of it.

## What it would take

| Piece | Where | Size of the job |
|---|---|---|
| Wasm back end: i64 arithmetic, linear-memory blocks, `call_indirect` through a `funcref` slot table (direct calls in release builds), traps as `unreachable` | `src/codegen.c` (third back end), a Wasm binary writer beside `src/elf.c` | Large. Wasm's `i64.div_s` traps on zero and on `MIN/-1`, and `i64.rem_s` traps on zero, while Pure defines `x/0 = 0`, `x%0 = x`, `MIN/-1 = MIN`, so every division needs guards (shifts are already mod 64 in Wasm). Every codegen change then lands three times, checked under Node or a browser in the sandbox. Node 22 is available here |
| Runtime in the module: arena reset per call, state copy between calls, the `bytes` primitives | generated into the module, no libc | Medium; the copy-out logic exists in `src/cli.c` |
| `framework/ui.pure`: events, effects, structured view (flat node array), diff to patches, `data-key` | `framework/` (the framework layer, not the core) | Medium |
| The shim and its browser test suite (Playwright, composition events, focus, axe-core) | `framework/` or a `web/` directory | Medium; the only JS in the stack |
| Prover: free `(arr bytes)` and `(arr R)` parameters; claims over structured views | `src/smt.c`, `src/theory.c` | Medium to large; core work that also helps server code |
| Hot reload in the browser: per-definition modules, `table.set`, push over WebSocket | `src/reload.c`, `framework/live.pure` | Medium |

Costs to weigh honestly:

- A third back end is a permanent tax on every codegen change, and it must match the other two bit for bit.
- There is no npm component ecosystem. Date pickers, rich text, charts and maps arrive as custom elements, or they get written.
- Browser devtools will show Wasm frames, not Pure source, until the module carries a name section and source maps.
- Accessibility can only be partly proved. Real browser checks remain.
- Crux's React app is about 210k lines of TypeScript. Porting it would dwarf everything above. The shim mounts on any element, so Pure islands can live inside the React app screen by screen, and that is the realistic path for Crux.

## Recommendation

Build it, staged, with numbers at each gate:

1. **Done here:** the architecture runs natively. `examples/ui.pure` has behaviour tests, exact selection and proofs over every event sequence.
2. **Next:** a Wasm back end for the subset `update`/`view` use, plus `framework/ui.pure` with a structured view, plus the shim and its browser tests. Gate: the todo app ships at 10 KB gzipped or less, and one real screen (a Crux-like list with a form) has measured size and keystroke latency against its React version.
3. **Then:** the prover gaps (array-of-block parameters, view claims) and browser hot reload.
4. **Adopt by island,** never by rewrite, and keep every page working without the Wasm. That keeps reach at the server-rendered 100% and makes the 97% that run Wasm a fast path rather than a requirement.

## Sources

- caniuse: [WebAssembly](https://caniuse.com/wasm), [bulk memory](https://caniuse.com/wasm-bulk-memory); data file [`Fyrd/caniuse` fulldata-json/data-2.0.json](https://github.com/Fyrd/caniuse) (updated 2026-12-12, StatCounter November 2026)
- Wasm feature support per browser: [webassembly.org/features](https://webassembly.org/features/) (`features.json` in `WebAssembly/website`)
- [js-framework-benchmark](https://github.com/krausest/js-framework-benchmark) results file (`webdriver-ts-results/src/results.ts`, master as of 2026-12-14); interactive table at krausest.github.io/js-framework-benchmark
- [HTTP Archive Web Almanac 2024, JavaScript](https://almanac.httparchive.org/en/2024/javascript): median 558 KB of JS on mobile
- [Mozilla Hacks: Calls between JavaScript and WebAssembly are finally fast](https://hacks.mozilla.org/2018/10/calls-between-javascript-and-webassembly-are-finally-fast-🎉/) (2018)
- [V8: WebAssembly compilation pipeline](https://v8.dev/docs/wasm-compilation-pipeline), [Liftoff](https://v8.dev/blog/liftoff)
- Lockdown Mode: [9to5Mac](https://9to5mac.com/2022/07/25/lockdown-mode-ios-16-restricts-web-browsing/), [WebKit bug 273824](https://bugs.webkit.org/show_bug.cgi?id=273824); Edge: [Browse more safely with Microsoft Edge](https://learn.microsoft.com/en-us/DeployEdge/microsoft-edge-security-browse-safer)
- Elm's size story: [Small Assets without the Headache](https://elm-lang.org/blog/small-assets-without-the-headache); [idiomorph](https://github.com/bigskysoftware/idiomorph) (about 3.2 KB gzipped, for comparison with the shim's morph)
- Measured here: React 19.3.1 and Preact 11.3.0 bundles with esbuild 0.28.2; clang 18.1.3 `--target=wasm32` on `bench/kernels.c`; `pure disasm`, `pure test`, `pure prove`, `pure session` on `examples/ui.pure` (sandbox Xeon)
