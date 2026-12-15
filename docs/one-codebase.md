# One codebase on the server and in the browser (and do we need an API?)

Nat asked, December 2026, for two things. First, the same pure logic should run in the browser for optimistic UI and offline use, checked to agree with the server, with great care about bundle size. Second: "if the frontend is Pure, do we need to be thinking in APIs? Could you just write code that accesses the DB from the frontend?" This document says what was built, what it measured, and how far the second idea goes. The prototype is the feed app's home page (`examples/app/client.pure`).

## What exists now

- **The database runs in Wasm** (`lib/wdb.pure`, `docs/frontend-wasm.md`). Every db primitive is written in Pure as a sorted key/value array, so a function over a `db` compiles to Wasm unchanged: a table's lookups, saves, checks and pages, `db-fold`. wasm-check over every example, lib and framework file: 12,099 tests agree, 0 differ (before this change, 447 of them trapped in Wasm).
- **The page holds a slice of the database and renders it with the server's own functions.** The feed's home island boots from a slice (`home-slice`: the viewer's 20 newest timeline rows, their posts, the follow rows that decide what shows, the authors' user rows without password hashes, and the post sequence). It renders that slice with the server's own `timeline`, the same function the server renders with. The server renders the island's first view natively, and the module resumes it with no DOM change (checked in Chromium).
- **Writes are calls, not endpoints.** `(sum act (post (body bytes)))` lists the app's writes, and `run-act` dispatches to the app's own write functions (`add-post`: the post table's checks, the author's and followers' timeline rows). When you post, the island:
  1. runs the call on its slice at once, so the post shows before any answer and while offline;
  2. queues the call in the outbox (`framework/outbox.pure`), which keeps it across reloads, sends one at a time, retries after failures, and carries a key so a resend is answered without running twice;
  3. receives the answer to `POST /sync`, which runs the same call on the real database as the session's user and returns the viewer's fresh slice. That slice replaces the island's, and the calls still queued are replayed over it.

  Adding a write means adding a variant and a case arm, with no route, handler, JSON shape or client fetch code. The server trusts nothing from the browser except the call's arguments, and the viewer comes from the session, so authorization lives in the write function and is always rerun on the server.
- **Agreement.**
  - **By construction:** it is the same source, so there is no second implementation to drift.
  - **Between back ends:** wasm-check runs every test natively and in Wasm and compares the results.
  - **Tested on the feed fixtures:** the timeline rendered from the slice equals the timeline rendered from the whole database, in two locales and zones (`fc-slice-renders-like-the-server`). After the server's answer, the island's timeline equals the server's timeline from the real database (`fc-server-answer-replaces-the-slice`). The slice holds no password hash, session, email or other user's timeline (`fc-slice-keeps-secrets`).
  - **Proved:** the island queues only posts the post table accepts (`fc-queues-only-valid-posts`). Every feed status claim (`app-no-5xx` and friends) still proves with the two new handlers.
- **In a browser,** `node tests/feed-browser.cjs` runs 11 checks against `pure serve` with a database, all passing:
  - the island resumes the server's page with no DOM change;
  - a post shows, escaped, with its predicted id, while the server's answer is held back;
  - the answer then changes nothing but the server's timestamp;
  - a blank post never leaves the page;
  - offline posts show at once, are kept in localStorage, and are stored once each, in order, when the page is back online;
  - following someone backfills your timeline, and their next post reaches your page live, over the feed channel: the island refetches its slice.

## Bundle size

`tools/bundle.py` now guards every front end's gzipped size exactly, in CI. Any growth fails until the PR updates `bench/bundle-baseline.json` and says why. The feed island is **15,898 bytes gzipped** (37 KB raw). That covers the db engine, the tables it touches, the timeline, the outbox, JSON for the flags, English and French, and time formatting for one zone. Code bytes before gzip (`tools/bundle.py --why feed`):

| Part | Raw code |
|---|---|
| Framework: time 3.8 KB, outbox 3.8, i18n 3.4, json 3.1, bytes 2.9, html 2.0, ui 1.7, runtime 1.9 | about 22.6 KB |
| The island itself (`fc.*`) | 2.1 KB |
| Shared app logic: tables `post`, `inbox`, `follows`, `user` (1.3 KB), table helpers 0.6, `timeline`, `walk-ids`, `feed-walk`, `add-post`, `fan-out`, `keep`, the post item | about 3.5 KB |
| The database (`lib/wdb.pure`) | 0.95 KB |

None of the server-only code reaches the module: passwords (scrypt), sessions and CSRF (`mac`), mail, S3, jobs or uploads. A module contains only what its step entry reaches, and the guard turns any new reach into a visible diff. Two rules kept it small:

- The view carries one time zone's record (`lib/zone.pure`, a few hundred bytes), not the tz database, which is 63 KB gzipped. The server's view now does the same, so both render with the same bytes.
- A function the island calls must not reach a server-only primitive. `pure wasm` names any it does, at build time (`X has no WebAssembly version (it traps there)`).

## Can the API disappear? Feasibility

**Writes: yes, and it works today.** A write is a function of (database, viewer, arguments, time). It is pure, so the browser can run it for a prediction and the server can run it for the truth. The "API" shrinks to one sum of calls, which is the whole wire contract. Optimistic UI, offline queuing, idempotent resends and conflict correction come from the framework, not from per-endpoint code. Conflicts are settled by rebasing: the page shows the server's latest slice with its own queued calls replayed over it. If someone else wrote meanwhile, or the server refused the call, the next answer corrects the page. The one visible effect is a predicted id or timestamp being replaced (a post predicted as `post-7` becomes `post-8` if another post landed first).

**Reads: yes, but they need a rule for what may leave the server.** Nat's point is right: the page must never download everything it may read. Reads therefore have two parts:

- **The read rule** (what a viewer may see). It is enforced on the server, row by row and column by column: the feed's `readable` and `shown-value` keep user rows without the password hash, posts, the post sequence, and the viewer's own timeline and follow rows. Every other key stays on the server, whatever the reads touched: sessions, emails, files, outbox keys, indexes, other people's timelines and follows.
- **The slice** (what this view reads now). It is computed on the server per view and per page of results, and only that crosses. The prototype ships 20 timeline rows and their dependencies, not the feed.

**The slice is computed, not written.** `island-of` runs what the island will run (its `timeline`, and `add-post` on a copy that is never committed, so a prediction has the rows it reads) on the real database under `(db-watch d)`, and `(db-seen d x)` answers the rows those reads observed (`docs/db.md`). The read rule filters them. Nothing lists rows by hand, so a change to `timeline` or `add-post` changes the slice with it. Point reads and scans (get, has, seek, next, prev) answer on any subset that holds the keys they observed, because no key of the database lies between a probe and its answer. Ranks and counts answer relative to the slice, which is right for a page of a range (the feed pages its timeline by rank) and wrong for a total ("1,204 posts"). So the server runs the island's reads once more on the filtered slice and compares the bytes with the first run (`agrees`). If they differ, the page is served without the island: the same view, rendered on the server, never a wrong number. This costs one more run of the island's reads per page view. Measured on the fixture world: ada's slice is 6 rows; the raw reads also touched bob's follow row and the `by-to` index entry through the post's fan-out, which the rule drops (`fc-slice-is-what-was-read`).

The OCC read log (`dbl_*`) was not reused: it logs intervals, and a rank logs everything below its key, which would ship whole tables. The slice notes answered keys instead.

What remains:

- when the island asks for more (scrolling, opening a post), it asks the server to run the same read for the new parameters;
- a claim that every shipped row satisfies the rule (the loop over the slice stays `unknown` for now; a test checks it on the fixtures).

At that point an app is tables plus pure functions, and the code never mentions a request or a response.

**What it cannot do, and the costs:**

- **Code you ship is code users can read.** A write's checks run in the browser, so business rules inside shared functions are visible. Keep secrets, such as fraud rules or keys, in server-only functions. A write can call those only on the server, so it cannot be predicted and gets no optimistic preview.
- **Writes that need secrets or entropy** (signup with scrypt, sessions, signed links) stay server calls. The browser shows them as waiting rather than predicting them.
- **The browser's db is a sorted array:** reads are O(log n) and writes O(n). That is right for slices of hundreds of rows, not for a whole dataset. The slice text is capped at 2,000 rows and is hex in JSON for now. A binary body would halve its raw size, although gzip already removes most of the cost.
- **Predictions can be wrong.** The rebase fixes them, but a UI that must never show a wrong id has to show the call as waiting instead.
- **Live updates refetch the slice** instead of patching it. That is simple and exact, and it costs one small GET per event.

**Verdict.** It is feasible, and it fits Pure better than most stacks. Functions are pure and total, the database is a value, and the same compiler targets both sides, so "call the db from the front end" becomes "run the same function on a slice, and let the server rerun it". Automatic slices and the server-side read rule are built (above). Next: paging more rows on demand through the same reads, a claim that every shipped row satisfies the rule, and moving Pure Draw's rooms and the other example pages onto calls.
