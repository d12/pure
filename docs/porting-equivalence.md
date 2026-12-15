# Porting a Rails and React app with evidence that it behaves the same

Status: method chosen and prototyped end to end on Crux (December 2026). Built: `tools/railsrecord.rb` (Rails request specs recorded as traces), `tools/replay.py` (each trace replayed through the Pure port, responses and rows compared), `framework/replay.pure` and the port's adapter `apps/crux/replay.pure`, `dump.T` row writers from `tools/railsschema.py` with their column writers in `lib/pgcopy.pure`, and two options on `tools/portcheck.js` (sign in first, refuse other origins). Not built yet: side effects in traces, a recorder for live traffic, shadowing.

The question: Crux (`d12/crux-app`, read-only) is a Rails 8.1 API with 849 routes, 189 tables and 85 Sidekiq jobs, plus a React SPA. How do we move it to Pure and know, rather than hope, that users see the same app?

## The approach

Equivalence is shown by evidence the old app produces about itself, compared mechanically against the port. Nothing is judged by reading code. Six layers, from cheapest to most realistic:

1. **The old app's own tests, replayed (built).** Every request a Rails request spec makes becomes a trace: the rows of every ported table before the request, the request as Rails received it, the signed-in user, the clock, the response, and the rows after it. The port replays the trace from the same rows and must give the same status, the same body (as JSON, key order aside) and the same rows. Crux has 3,448 request examples in 265 files, so the port inherits 3,448 oracles written by people who knew what Crux should do, without anyone writing a test for Pure. A route counts as ported when every trace that reaches it replays the same.
2. **The data, round-tripped (built).** `pure load` reads Postgres rows through the port's row functions. `dump.T` writes them back as Postgres would. Export, load and dump the production database at cutover, and every row that comes back different is a column the mapping changes. The replay already reports this for every trace ("row mapping folds").
3. **The real front end, unchanged (decision).** The React bundle is served by Pure exactly as built for Rails. With the same JavaScript, the front end behaves the same if the shell and every API response do, so layer 1 covers most of it. This removes front-end translation risk from the port. A later move to a Pure/Wasm front end is a separate project with its own gate (layer 4).
4. **Screens, compared (built for one screen).** The same seeded data goes into both servers: Crux's dev seeds, exported with `schema.sh` and loaded with `pure load`. `tools/portcheck.js` then compares a screen as the same user by pixels and by each element's style, box and text. The next step is Crux's own Playwright suite (307 tests in 66 files) run against Pure with `CRUX_URL`. It already runs against a dev server with the seeds loaded and acts as the seeded admin, which `apps/crux/dev.conf` mirrors.
5. **Side effects (to build).** Jobs enqueued, mail delivered and outgoing HTTP calls (Stripe, Cloudflare, push) go into the trace beside the rows, recorded from Sidekiq's test mode, ActionMailer's deliveries and WebMock. They are compared with what the port's handlers emit (jobs in its tables, mail in its outbox, calls through flows). Jobs get traces of their own: the arguments, the rows before and the rows after.
6. **Production, shadowed (to build).** Before cutover, mirror production GETs to a Pure server on a recent copy of the data and compare responses for a week or two, then compare writes the same way against a snapshot. Specs exercise fictional data, and production shows the real distributions: long names, odd time zones, old rows written by code that no longer exists.

Where Pure can do better than equality, it should: a claim proved over every input (a guest never writes, a cross-site request never commits) replaces the one example a spec checked. That comes after equality, never instead of it.

## What the prototype showed

Sandbox Xeon, Crux's Rails app on Ruby 3.3.6 (Crux pins 3.4.12; the only change was a spec helper that loads routes before Devise's `sign_in`) and Postgres 16, in a scratch copy outside both repositories.

**Recording.** Three request spec files (gyms, offline logging, climbs) give 200 examples and 299 traces, 4.0 MB of JSON. The run takes 22.1 s with the recorder and 18.9 s without, so the recorder adds about 11 ms per request: two snapshots of 27 tables through the spec's own transaction.

**Replaying only what a change reaches.** `tools/replay.py` keeps each trace's result in build/replay/cache.json with
the definitions its run executed (`pure query` under `PURE_EXEC_TRACE` runs the form as traced code and lists every
definition it entered with its shallow hash; `pure load` lists what its row functions can reach). A rerun reuses the
result while the trace, the compiler, every record and contract (`pure shallow`), the schema export, the options and
each of those definitions are unchanged: the rule `pure test` selects by. An edit to one handler replays only the
traces that entered it (on four synthetic traces, changing `api-climb`'s 404 replayed 1 and reused 3; a comment edit
replayed none). `--all` replays everything.

**One process (the default; `--per-trace` is the old way).** Each trace used to start four processes (two `pure load`, two `pure query`), and a
start, which loads and compiles the port, is about 90 ms of the ~0.1 s each takes. With `--one-process` every job keeps
one `pure query` console open; per trace it sends one form that loads the rows into a database value (`db-empty` and
the port's `load.T` functions, through loaders tools/replay.py generates per table), runs the request and dumps both
sides. Traced code is compiled once per console, before the forms fork. 400 synthetic Crux traces (rows in `gyms`, four
routes) take 1.7 s instead of 42 s (sandbox Xeon, -j 4), with identical results; an edit to one handler then replays
only its traces. It skips one thing `pure load` does: the whole-table validation pass after loading. On the 1,492 real
Crux traces (with `--alias` and `--lockbox`, -j 4) both modes gave identical results, 3 min 0.7 s against 8.3 s, so it is the
default; `--per-trace` runs the old way.

**Replay.** 299 traces take 51 s, 0.17 s each. Each trace costs two `pure load` runs and two `pure query` runs, every one of them loading the port from scratch. Result:

| Outcome | Traces |
|---|---|
| Same status, body and rows | 15 |
| The port does not answer the route (404 "Not found") | 105 |
| Form-encoded params, which the SPA never sends (below) | 58 |
| Answered differently | 121 |

The differences in routes the port claims to have ported are real bugs, none of which its own 118 tests caught:

- `hold_colors`, a Postgres text array (`{Red,Orange}`), reached the JSON as `null`. **The React climbs screen crashed on it** (layer 4, below). Fixed in this change: `pg.array` in `lib/pgcopy.pure` reads Postgres arrays, and the gym shape uses it.
- A send dated the way the app's offline outbox writes it (`"Sat Nov 28 2026"`) is backdated by Rails to that day. The port records it at the current time.
- Rails adds the wall's height to `users.cm_climbed` on every send. The port leaves it alone.
- A new climb session gets `private_comments_count` NULL in Rails and 0 in the port.
- An ungraded climb (`"?"`) gets `grade_index` 0 in Rails and 1 in the port.
- `custom_climbs_paginated` with `active=All` or `sort=grade` returns an empty page (the filters are not ported).
- Default gym icons and banners: Rails draws generated art (`/gym-art/topo/...`), and the port uses one PNG. `wall.adjustable_wall` is `null` in Rails and `false` in the port. `can_scan_photos`, `climb_appearance`, `entitlements` and `foot_rules` have different defaults.
- Error texts differ ("Could not find gym" against "Couldn't find that gym").

The **form params** row is a finding about method, not about the port. Specs often post `params:` without `as: :json`, and Rails reads form bodies and JSON bodies the same way. The port reads JSON only, which is what the React app sends. One of two things has to happen: the framework reads form bodies into the same parameters as JSON, with Rails' string coercion (needed anyway if any client posts forms), or the recorder re-encodes those specs as JSON. The first is more faithful. **Done:** `framework/params.pure` reads parameters as Rails does (JSON body, form body, multipart, query; `a[b]` and `a.b` paths, `k[]` arrays, ActiveModel's boolean cast, `String#to_i`), and the port's body readers (`body-int`, `body-str`, `body-bool`, `body-has`, `body-num`, `body-ints`) go through it, so those 58 traces now reach the handlers.

**Whole suite.** Recording every request spec of Crux (265 files, 3,709 examples, 3 failing only on query-count assertions) took 14.6 min and gave 9,402 request/response exchanges over 409 routes (177 MB). In a first replay against a running `pure serve` (not the in-process `tools/replay.py`), 74 of the port's ported routes were recorded; on 703 exchanges against them, 147 were the same, 549 differed and 7 were missing, and 25 routes were the same on every exchange. Most differences are the defaults and texts listed above repeated across many specs (`users.mentionable`, error texts, gym art); the replay groups them by field so one fix closes many.

**Data fidelity.** Every trace's rows were also compared with their own load and dump. The mapping folds, as designed: microseconds into milliseconds (`created_at`, `updated_at`), NULL and `""` in text columns, and NULL and `false` in booleans. `railsschema.py --options` keeps NULLs apart and is the setting for the real port. Encrypted columns are not compared.

**One screen.** This compares the climbs list at 393x851 as the seeded admin, with the same seeds in both servers: 15,634 rows over 27 tables, loaded in under a second. Requests to other origins were refused on both sides.

- Before the fix, the Pure screen was the app's error page and 91% of pixels differed. The browser console named the cause (`Cannot read properties of null (reading 'map')`), and it was the `hold_colors` difference the replay had already listed.
- After the fix, 2.3% of pixels differ: the shell's head and SEO block, a development-only button, and boot props that lack fields Rails sends (`authedUser.accountDeletionScheduledFor`, `administratedGyms`, ...). Each one is named by portcheck's element report.

One lesson: before portcheck refused other origins, the crashed Pure page reported its error to Crux's real Sentry from the sandbox. Use `PORTCHECK_LOCAL_ONLY=1` for any app that has an error reporter or analytics.

## How to run it

```
# Rails side, in a scratch copy of the app (bundle install, Postgres, rails parallel:create parallel:load_schema;
# not parallel:setup, which seeds). RECORD_SQL is an export of EVERY table (railsschema.py without --only, written
# outside the repository) so a trace also shows writes to tables the port does not have yet.
python3 tools/railsschema.py ../crux-app/db/schema.rb -o /tmp/full/schema
RECORD_DIR=/tmp/traces RECORD_SQL=/tmp/full/schema.sh \
  bundle exec parallel_rspec -n 4 -o "-r $PURE/tools/railsrecord.rb" spec/requests     # /tmp/traces/p1..p4

# Pure side (-j: traces at once; --route: only traces of matching routes; --by-route: per-route table with the
# commonest differences folded over indexes and ids):
python3 tools/replay.py --sql apps/crux/schema.sh --app apps/crux/replay.pure /tmp/traces --by-route \
  [--route 'POST /api/send_climb'] [--alias REAL_HASH=ACCOUNT_HASH] [--ignore-json '$.path'] [--ignore-col table.column] [--json] [--keep DIR]

# One screen, both servers on the same seeds (dev-sign-in on in the Pure config):
PORTCHECK_LOCAL_ONLY=1 PORTCHECK_FIRST_PORT=http://127.0.0.1:8080/dev/sign_in/2 \
  node tools/portcheck.js http://127.0.0.1:3000/app/gyms/demo-gym/climbs http://127.0.0.1:8080/app/gyms/demo-gym/climbs OUT 393x851
```

Traces hold the spec's fictional factory rows, but they also carry whatever settings the old app's test environment holds (the Cloudflare account hash appears in image URLs). Keep them out of the repository. `--alias` maps such a value to the port's placeholder at run time.

**Restart (2026-12-15).** All 265 request spec files recorded in 6 min with 4 processes (every table, 189): 9,059 traces over the routes the specs reach; the 3% not recorded are image uploads with binary bodies (not JSON-encodable yet) and specs that assert query counts (the recorder's snapshots add queries). Replayed in 8 min with `-j 4`. On the 106 recorded routes ROUTES.md marks as ported: 1,492 traces, 394 the same, 26 routes the same on every trace. The commonest differences: status (404 vs 200 for a missing or forbidden row), `grade_index`, `wall.adjustable_wall`, `rating` left out, error texts in the user's locale (Rails translates them; the port has English only), and writes to tables the port lacks (`community_leaderboard_point_events`, `idempotency_keys`). After two batches of fixes (Rails semantics for grade index, ratings, setters, self-only user fields and feed visibility; leaderboard points; sends rewritten after `Send`'s callbacks; idempotency keys and the outbox; client time; every error text taken from Crux's own translation files and given in the user's language), 579 of the 1,492 are the same. The recorder now also keeps the client-time, idempotency, referer, user-agent and forwarding headers and base64-encodes binary bodies (image uploads), which brought the recording to 9,385 traces; the 9 examples it cannot record assert query counts or call an outside service. Further batches (plans and staff roles, adjustable-wall angles, teams and minors' privacy, team climbs and wall angles on post_climb) bring it to 859 of 1,492; team climbs in the gym's climb list (`team`, `team_unsent`, `include_teams`, the climb's `team` badge) and both climb types when no `type` is asked bring it to 920. JSON keys in Blueprinter's order (the identifier, then every field by name, `tools/tsshapes.py`; stored idempotent responses are compared as text), comment checks (parents read-only on team climbs, a video's angle) and the replay tool showing a long cell from its first difference bring it to 943. Gyms' default art URLs (GymDefaultArt's initials through `lib/rx`'s Unicode properties, `lib/case` and `lib/norm`; the SVG drawing is not ported) and the recording's Lockbox key (`tools/replay.py --lockbox`, the all-zero key Crux's specs use) bring it to 961; team-climb rules on edits, unsets, sends, ratings and grade suggestions (archived teams, parents read-only, coaches editing) and set-angle checks bring it to 972; active users (the gym page's Referer records a visit; climbers counted from sends and visits) bring it to 989; comment attachments' video and Stream URLs (the Stream customer code is a placeholder, mapped with `--alias` at replay) bring it to 1,006; team minors hidden from the viewer (comments, replies and their fist bumpers 404 or leave them out, sends lists skip them, an @mention of one reads "@Hidden climber" in the user's language, from Crux's competitions catalog through `apierrors.py`) bring it to 1,030; the privacy lock (profileHiddenLocked and its reason, 422 on making a minor's profile public or sharing on Instagram), the current user's viewAs, climbs_at_official_climbs_gym and Supporters page announcement, and form-encoded patreon settings bring it to 1,049; drafts open to site admins and the gym's staff, unset leaving unset_at alone, comments and replies dated by client time and a send's updated_at by the server bring it to 1,081; wall photos (WallPhoto.for_upload, the wall's current_photo and its hold scan) and wall changes (created, updated with jsonb before/after, deleted, retired) bring it to 1,103; wall permissions by staff role (manage_climbs), the gym catalog's error texts (`apierrors.py` CATALOGS: `gym-error`), angles kept where a climb has data, the range taken from the angles, HD copies, retired walls and the blueprint's scanned_photo_wall and number_of_climbs bring it to 1,126. A climb's save now files its photo (assign_wall_photo, wall_photo_id), moves the form's hold scan onto it and sets the focus point (update_image_focus_point, floats printed as Ruby does by `f->bytes`); render specs (ClimbRenderSpec as jsonb prints it, drawn with the gym's style and look) bring it to 1,128; the rest of those traces differ on hold scan edits. Staff roles by the gym's plan (GymAdmin.assignable_roles, no staff rights at a community-run free gym), the gym catalog's texts on staff endpoints, select_gym's form params and comment pins (pinnable_by?, updated_at only on a change) bring it to 1,146; notification texts in the app language (Crux's notifications catalog through `apierrors.py`) and has_beta_videos bring it to 1,154; a climb image id that keeps NULL apart from "" (filled with "" when a drawn climb has no upload), image_width/height falling back to the whole photo, Ruby's spelling of rating and sends cursors and a 404 for a list the viewer may not see bring it to 1,165; grades at an adjustable wall's other angles (angle_grades on post and edit, checked before anything is saved; ClimbAngleGrade rows refreshed as Rails does after a climb save, a send, an unsend and a grade suggestion, which is now per angle) bring it to 1,187; the app pages' before_actions (make_mentionable!, the language cookie from ?lang or Accept-Language, remember_user_locale), /app redirecting to a full URL, an unsend nullifying its attempts and outbox rows stored before identity payloads (response_body NULL) bring it to 1,196. Two more routes ported: the gym sync's state (GET /api/gyms/:gym_slug/climb_sync_state, ClimbSyncState: signatures are sha1 of Ruby's to_json of the same values, so they come out identical; 304 on If-None-Match) and /api/deployed_version, 332 traces, which brings the count to 1,526 of 1,824. The Alphabetical sort and name_order follow LOWER(name) in the recording database's C collation (ASCII-only lowering, byte order). The gym sync's climb details (GET /api/gyms/:gym_slug/climb_details: comments, sends, grade suggestions at the set angle, lists, badge list, rating and suggestion per climb, authors cut to AUTHOR_FIELDS) and private gyms' allowlists (Gym#findable_by?) bring it to 1,557 of 1,856; counting attempts (POST /api/update_attempts_count: pending attempts on the climber's session for the day, or a first send's, per angle) brings it to 1,593 of 1,893; a send's page (GET /api/sends/:id, missing to viewers outside a team climb or a hidden team minor) brings it to 1,615 of 1,919. The Stats tab's progress report (GET /api/users/:user_id/progress/:gym_slug, UserProgress: sessions, week streaks and the calendar at every gym, grades at the send's angle per gym, first sends per tick, attempts and sessions towards them, milestones, projects, styles and starter goals, all without team climbs the viewer can't see; Float#round as Ruby's round_half_up) replays the same on all 27 of its traces: 1,642 of 1,946. A climber's sessions (GET /api/users/:id/climb_sessions, ClimbSessionBlueprint internal: the gym, the sends the viewer may see with their climbs, someone else's sessions of nothing but hidden team climbs left out) and the session page (GET /api/sessions/:gym/:date: each send's attempts that day and flash, attempts by climb, notes, attempted climbs, personal best), with a gym's send count skipping NULL sends_count as SQL's SUM does, bring it to 1,675 of 1,983; the 4 left differ on competition climbs, which are not ported. The recorder now keeps the Authorization header, so the public API's specs (29 files, 324 traces of /api/v1) were recorded again with their API keys. The public API's first routes (`apps/crux/publicapi.pure`: the bearer key's user by SHA-256 digest, 401/400/403 before actions as PublicApiController's before_actions, GET /api/v1/users/:user_id in the default and authenticated views, GET /api/v1/gyms/:gym_slug) bring it to 1,749 of 2,065; Crux's rails_helper stubs PublicApiGymAccess off except in examples tagged `:public_api_gym_access`, so the replay's config turns the rule off too (`api-gym-limits-off = 1`; production keeps it on), and the 5 tagged traces differ. A climb in ClimbBlueprint's full view (GET /api/v1/climbs/:id: grades by angle, holds with their v0/v1 ids and photo-scaled masks, the photo, the active angle, sends with logged attempts, number_of_sends without hidden team minors' sends) brings it to 1,773 of 2,091; the climb renderer's signed image URLs, and competition climbs are not ported. Logging a send (POST /api/v1/climbs/:id/sends: Send's callbacks as the app's, the date, attempts and angle checks with the public API's texts) and merged climbs (ClimbMerge.resolve: an id merged into another climb names the kept climb, and a send there defaults to the merge's angle; the `climb_merges` table is now generated) bring it to 1,800 of 2,117. Since PR 369 a replay reruns only the traces an edit reaches (509 of 1,492 for this batch). A nullable text column whose NULL and "" the app tells apart (climbs.description) is generated as option<bytes> (`railsschema.py --opt`, `tsshapes.py --opt`).

## What is pinned and what is compared

- **The clock.** The recorder freezes time at a whole millisecond for the request (`travel_to`), unless the spec froze it already, and the replay gives the port that instant as `http.request now`.
- **Ids.** Before each request the recorder sets each table's sequence to its highest id, so Postgres hands out max+1, as `T.next-id` does after a load.
- **The user.** The recorder reads Warden's user after the request, and the adapter turns it into the session cookie the port's sign-in sets. How each side authenticates is not compared, only who the request ran as.
- **Responses.** The status, the `Location` header and the body are compared. JSON bodies are compared by value, so key order is ignored and `1` differs from `true`. Other headers (cookies, caching) are recorded but not compared yet.
- **Rows.** Every table the port has is compared column by column, by id or by the whole row for composite keys, after both sides pass through the same row functions. A table the port lacks is invisible. The recorder should snapshot every table and report "Rails wrote X, which the port has no table for".

## Plan and effort

Agent-days are one agent thread for a working day, measured against this project's pace: about 112 routes were ported in the first two days of port threads, to a lower bar than trace equality.

| Step | What | Effort |
|---|---|---|
| 0 | Harden the tools: snapshot all tables; side effects in traces (Sidekiq, mail, WebMock); a Rack middleware so e2e and dev traffic record too; `pure replay` in one process (one compile, databases as values) to make replay about 10x faster; form params in the framework; a CI job replaying traces from the fictional seeds | 4-6 |
| 1 | Record all 3,448 request examples; port route by route until every trace on it replays the same, regenerating the schema with `--options` first | 15-25 |
| 2 | Jobs: record each Sidekiq job's arguments and rows, port the 85 jobs to `--tick` jobs with the same traces | 5-8 |
| 3 | Screens: Crux's 307 Playwright tests against Pure; portcheck on the main screens at phone and desktop sizes | 4-6 |
| 4 | Shadow production GETs, then writes on a snapshot; the round-trip fidelity check on the full export; cutover | 3-4 plus 1-2 weeks of shadowing |

That is about 30 to 50 agent-days: 3 to 5 weeks with 3 or 4 threads in parallel, plus the shadow period. Crux's own code is never changed. The recorder is loaded with `rspec -r`, and its only intervention is in the test process.
