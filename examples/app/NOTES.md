# The feed app for agents: how it is wired and how to change it

`examples/app/feed.pure` (one file, about 900 lines). Find lines with `build/pure map examples/app/feed.pure NAME`. Run the suite with `make app-feed`, or narrow it with `PURE_TEST_ONLY=app-NAME build/pure test examples/app/feed.pure`.

## Request path
- **`main ((d db) (x live.in)) live.out`.** The server entry. It frames HTTP, sends WebSocket upgrades and frames to `cable-command`, and runs `handle`. It then adds live topics for what the commit changed: `post-topics d0 d1`.
- **`handle`.** Checks CSRF and JSON validity, then calls `respond`.
- **`respond`.** Calls `classify r`, which returns a `route`:
  - `pub proute` or `priv aroute`, sums with one variant per endpoint;
  - `missing` (404) or `bad-method` (405).
- **Auth.** `gate` answers 401 for a `priv` route without a live session. Then `run-pub` or `run-priv` `case`s on the variant and calls the handler. A `priv` handler gets `uid` and cannot forget the auth check.
- **Handlers.** They have the shape `(def NAME ((d db) uid (r req)) res ...)` and answer with:
  - `(reply d STATUS json)`;
  - `(err d STATUS "msg")`;
  - `(none d)` (204);
  - `(web d http.response)`.
- **The database.** Answering with `d` (the input) drops every write. Answering with `d2` commits them.
- **Request inputs.** `(param r "name")` reads a form field or a JSON key, whichever the request carries. `(. req body r)` is the raw body.

## Adding an endpoint
1. Add a variant to `proute` or `aroute`, and a branch to `classify`. For a path with segments, copy the `/posts/ID` or `/follow/NAME` branches: `seg`, `id-seg`, `nsegs`, `priv-if`, `pub-if`. The `if` chain ends in one long run of `)`. Add one `)` there per new `if`, then run `build/pure fmt --parens`.
2. Add a `case` arm in `run-priv` or `run-pub`. These are the only `case` sites for the two sums.
3. Add a status summary next to the others: `(summary app-NAME-status NAME ((d db) uid (r req)) o (ok-status o))`.
   - The router claims (`app-priv-status`, `app-pub-status`, then `app-no-5xx`) are proved from handler summaries alone, so a handler without one makes them read its whole body.
   - The trade-off: a handler with a summary is opaque to every other claim. For a claim about its writes (like `bounded-app-delete-others-noop`), give the helper that writes the claim instead.
4. Add the route to the header comment, and extend the test `app-every-private-route-needs-a-session` for a private route.
5. Non-GET methods need the CSRF token with a cookie session. Bearer requests don't. `handle` already enforces this.

## Storage
- **Tables.** `user`, `email`, `token` (sessions), `post`, `follows`, `inbox` (fan-out timeline).
  - The prefixes `U u e s p f t` are taken. Library raw keys start with `~`.
  - Generated API: `docs/tables.md`, or `build/pure map examples/app/feed.pure post.`.
- **A new field in an existing table** changes its layout, so `pure serve --db` refuses an old database until a `(migration ...)` exists. See `users-scrypt`, from `user-v1` to `user`.
- **A new table** needs no migration: an empty table is stamped at start-up. For optional per-user data (like `email`), prefer a new table keyed by the user id.
- **Validation and saves.**
  - `(check NAME rule)` clauses validate on save, and `T.saved` then has an `invalid` arm. `post-error` and `user-error` turn a rule into a message.
  - Saves that cannot clash are wrapped: `follow-put`, `tl-put`.
- **Deletes.** `(references NAME T field)` plus `(has C NAME cascade)` make `T.del` delete dependent rows.

## JSON and HTML
- **JSON.**
  - `post-obj` builds a post's JSON, and `post-json d p` adds the author's name. `post-obj-cached` is `(cached ...)`, so it is keyed by the arguments: pass any new value as an argument.
  - Post pages are views: `author-page-cached` and `feed-page-cached` are `(cached ...)` of functions taking the db first, so `pure serve` keeps a page until a commit writes a key it read (`docs/caching.md`). A new list endpoint can do the same; check it with `tests/views.py`.
  - `profile-fields` builds the shared part of `GET /me` (`me`) and `GET /users/NAME` (`profile`).
  - `jf` / `jf+` are the app's field builders.
- **HTML.**
  - The page is `home`, through `page`, `signed-in` and `post-item` -> `post-li` (also cached).
  - Words come from the catalog sum `t`, with an `en`/`fr` arm per variant. `tr` translates a word and `trn` a plural.
  - Adding a variant to `t` means updating `t.en`, `t.fr`, `t-all`, `t-args`, `t-counted` and the loop bounds in `app-catalogs-well-formed`.

## Live updates (WebSocket at `/cable`, `framework/live.pure`, `docs/live.md`)
- **Channels.** `ch-feed` (your timeline) and `ch-posts` (one author's posts). `channel-of` maps a client's name to a channel, and `channel-name` maps it back.
- **Delivery is by cursor, not by payload.**
  - A commit only names topics: `post-topics` fires for post ids between `post.next-id d0` and `post.next-id d1`.
  - `sub-step` then rereads the database after each subscription's cursor (a post or inbox id) and advances it.
  - So anything that changes a row without making a new id (an edit, a like) is invisible to live delivery until it gets its own id sequence. That means a log table plus a channel whose cursor walks it.
- **Subscribing.** `cable-command` handles subscribe and unsubscribe. A connection holds at most `live.max-subs` subscriptions.

## Tests
- **Fixtures.**
  - `(world)`: ada is session 1 and has posts 1 and 2; bob is session 2 and follows ada; cy is session 3.
  - `signup-as` and `post-as` build more.
- **Requests.**
  - `(call d METHOD "/path?q" BODY session now)` sends a request and returns `res`.
  - `jcall` sends a JSON body.
  - `visit` goes through a cookie browser, and `signed-in-as` signs one in.
  - `(anon d METHOD PATH)` holds when the route answers 401 without a session.
- **Reading the result.** `(st r)` is the status, `(bd r)` the body, `(has r "text")` a substring check, and `(after r)` the database after the call.
- **Live.** `(main d (live.input BYTES "" now))` runs raw HTTP. `(pushed d st topics now)` runs a push, and `tok` gives a session's bearer token.
- **Reach.** Almost every test goes through `world` and therefore `handle`, so `pure map` reports ~85 of 90 tests reaching any handler. Use names (`PURE_TEST_ONLY=app-live,app-delete`) to narrow a run, and `make app-feed` for the final check.

## The home page island (`examples/app/client.pure`, `docs/one-codebase.md`)
- **What it is.** The post form and timeline of `GET /` are a Wasm module (`fc.main`). It holds the viewer's slice of the database (`home-slice`: computed by `island-of` from the rows `island-reads` observes under `db-watch`/`db-seen`, then filtered by the read rule `readable`/`shown-value`) and renders it with the server's own `timeline`. The server renders its first view in `signed-in` (`fc.island`).
- **Build and serve.** `build/pure wasm examples/app/client.pure -o DIR/feed.wasm --step fc.main --gzip`. Copy `framework/{ui,ui-x,ui-y,ui-net,ui-dev,wasm-host}.min.js` to `DIR/NAME.js`, then add `--files ui=DIR` to `pure serve`. `main` serves those files before routing. `node tests/feed-browser.cjs` does all of this.
- **Adding a write the island can make.** Add a variant to `act` and arms to `act-bytes`, `act-of` and `run-act`, all calling the same write function the JSON API uses (like `add-post`). The island sends it with `(sync.send box (act-bytes (make act ...)))`. `POST /sync` runs it, so it needs no route. If the island must show the write's effects, add the write's dry run to `island-reads` (as `add-post` is), so the slice holds the rows it reads. A new table the island reads needs an arm in `readable` (default: stays on the server). `fc-slice-is-what-was-read` checks that the reads agree on the slice.
- **Screens.** `scr` in feed.pure: `/`, `/?before=ID`, `/u/NAME`, each a URL (`scr-url`, `scr-at`) and a page the server renders (`home` reads `scr-of`). `screen` renders one; `island-reads` runs it for the slice. To add a screen: a variant, its arms in `scr-url`, `scr-make` and `screen`, a route to `home` in `classify`, and `nav-a` links to it (they open in the island and are preloaded). A table its reads touch needs an arm in `readable`. `GET /sync?s=URL,URL` answers several screens at once; `tests/feed-speed.cjs` measures click-to-paint on Slow 4G.
- **Bundle.** `python3 tools/bundle.py` (bundle `feed`, from the `; bundle:` line) must not grow without a reason in the PR. A function the island reaches must not reach server-only code (password, session, mail, storage, `mac`/`blake3`). `pure wasm` prints any such reach as "has no WebAssembly version".
- **Time zones.** `view.zone` is one zone's record (`zone.of NAME`, lib/zone.pure), not a tz index, so the module carries no tz database.
