# Porting an app with evidence that it behaves the same

Nat (2026-12-14): porting Crux's React/Rails app to Pure needs high confidence that the app behaves the same, front end
and back end. This is the plan, the tools that exist for it, and what they measured. Crux is the reference; nothing
here is specific to it except `apps/crux/parity.json`.

The rule: **a port is never trusted, it is measured.** Every claim of "behaves the same" is a number over recorded
behaviour of the original, per route, rerun on every change, with every difference either fixed or written down as
accepted. Equality is checked at the places users and other systems can see: HTTP answers, rows written, mail sent,
jobs queued, calls made to other services, and pixels and DOM in the browser.

## The layers, and what checks each

| Layer | Source of truth | Tool | Status |
|---|---|---|---|
| API and pages, per request | Crux's own request specs (265 files): each request with the database before and after | `tools/parity/record.rb` + `tools/parity/replay.py` | **works** (below) |
| The same, at scale | Production traffic, shadowed | the recorder in read-only mode + replay against a nightly import | planned |
| The front end, while it stays React | Crux's Playwright suite (67 files) run against the Pure server; the HTML shell's boot props compared as JSON | `bin/e2e` with `CRUX_URL` pointing at Pure | planned |
| The front end, once screens move to Pure/Wasm | The React screens, driven by the same scripts | `tools/portcheck.js` (pixels, computed styles, text per element) per step | the tool exists (`docs/porting.md`) |
| Jobs, mail, scheduled work | Crux's job and mailer specs | the recorder around `perform` and deliveries | planned |
| Data | Postgres | `pure load` counts and SHA-256 per table, `T.valid`; a round trip back to COPY for rollback | import done (`docs/import.md`); export back missing |
| What tests cannot cover | the port's own claims | `pure prove`: authorization per route, never 5xx | per app |

## 1. Recorded exchanges from the original's own specs

`tools/parity/record.rb` is loaded into Crux's RSpec run from outside its repository (Crux is not changed):

```
cd crux-app && PARITY_OUT=/tmp/corpus CI=1 bundle exec rspec -r ~/pure/tools/parity/record.rb spec/requests
```

It wraps `Rails.application.call`, so every request a request spec makes is written as one JSON line: the spec
(file:line, description), the route (`controller#action` from Crux's own routes), the request (method, path, query,
client headers, body), the response (status, headers, body), the signed-in user, the time, every non-empty table as
Postgres COPY text before the request and every table it changed after, the outgoing HTTP calls it made through
WebMock's stubs, the Sidekiq jobs it queued and the mails it delivered. The specs run inside a transaction, and the
snapshots read inside the same transaction, so they see exactly the rows the spec made. The corpus stays outside the
repository: specs can hold names and data that are not Pure's to publish.

`tools/parity/replay.py CONFIG CORPUS` then takes each exchange and:

1. loads the recorded `before` tables into a new database through the port's own row functions (`pure load`, the same
   path production data takes, `docs/import.md`), with the specs' Lockbox key;
2. serves the port on it, signs in as the spec's user (a development-only route), and sends the recorded request;
3. compares the answer: status, media type, `Location`, and the body (JSON compared as values; HTML by status only for
   now);
4. loads the recorded `after` tables the same way and compares the changed tables row by row with the port's database
   (`pure query`).

What counts as the same is a short, named list, because each rule is a place where a difference could hide:

- **New ids.** Rails' sequences are not rolled back between specs, so a row the request creates has some id N; the
  port gives 1 + the largest id it has. Ids of rows the request created are mapped from one to the other, in JSON
  (`id` values) and in rows (`*_id` columns).
- **"Now".** A timestamp the request made is compared as "made now" on each side (within `same_now_s`, 5 s), since
  the replay runs later than the recording. Timestamps that came from the recorded rows must match exactly.
- **`created_at`/`updated_at` of changed rows** are not compared (they are "now" by construction).
- Everything else must be equal: key sets, value types (`null` is not `0`, `false` is not absent), array order,
  error messages.

Each exchange ends as **same**, **differs** (with the first differences), **missing** (the port has no route: 404
where Rails answered otherwise) or **unloadable** (a recorded row the port's tables refuse, which is itself a finding).

### First run (2026-12-14)

Crux's 265 request spec files (3,709 examples) ran in 14.6 minutes with the recorder and gave **9,402 exchanges over
409 routes** (the 3 examples that failed count SQL queries, and the recorder's snapshots add queries). The first
replay, over the 114 files recorded first (3,294 exchanges), against `apps/crux` as it stood (112 of 844 routes
ported, paused):

| | exchanges | routes |
|---|---|---|
| on routes the port claims | 703 | 74 |
| the same | 147 | 25 with every exchange the same, 52 with at least one |
| different | 549 | |
| missing (404 from the port) | 7 | |

What the differences were, by exchange (an exchange can have several):

| Difference | Exchanges | Example |
|---|---|---|
| a JSON value | 391 | `climb.grade_index` 0 in Rails, 1 in the port; `climb.processed` true vs false; a wall's `adjustable_wall` null vs false |
| a JSON field on one side only | 300 | a comment's user without `compact_mode`, `send_animations_enabled` ...; `user_id` sent by the port only |
| a changed row | 102 | `climb_comments.pinned_at` set where Rails cleared it (the form-encoded `pinned=false`, now fixed) |
| an error message's words | 97 | "Permission denied." vs "You can't do that" |
| a status | 70 | 200 vs 403, 422 vs 200, 409 vs 200 |
| a media type | 7 | |

None of these were known before the replay: the port's own 379 tests pass, because they check what its author
expected. The replay checks what Crux does. Every row of this table is a bug in the port or a gap in the platform;
the full run's numbers replace these once the whole corpus is replayed.

## 2. Production traffic

Specs pin down what their authors thought of. Real traffic covers what users do. The same recorder, without the
database snapshots, logs a sample of production requests and responses (GETs first; signed-in requests with the user
id, never the cookie). They are replayed against a Pure instance loaded from the nightly import, and only requests
whose tables have not changed since the import are compared (by `updated_at` and counts), so the comparison is
between the same data. Writes are compared in a dark launch: Pure serves a copy of the database, its answers are
compared and thrown away. The gate for each route is a difference rate, measured for weeks, not a judgement.

## 3. The front end

While the front end stays Crux's React build (the plan: `docs/crux-gaps.md`, "What does not need to change"), the
browser runs the same code against either server, so front-end equality reduces to:

- every API answer the same (layer 1 and 2),
- the HTML shell the same: the boot props `app#show` embeds are JSON, compared as values; titles, meta tags,
  hreflang, CSP and cookies compared as text,
- Crux's own Playwright suite passing against the Pure server (`CRUX_URL=http://localhost:PORT bin/e2e`, `lib/dev_seeds.rb`'s
  data loaded through `pure load`), with a HAR of each run so the sequence of API calls each screen makes can be
  diffed between the two servers.

If screens move to Pure compiled to Wasm (`docs/frontend-wasm.md`), each screen is checked against the React one by
driving both with the same scripts (the e2e suite's steps, and interaction traces recorded from real sessions) and
comparing after every step: the DOM's text and structure, the accessibility tree, computed styles and pixels
(`tools/portcheck.js`, `docs/porting.md`), the URL, and the API calls made. Pixel equality is checked at the four
widths Crux supports, in light and dark themes and in each of its languages.

## 4. Behaviour that is not a request

- **Jobs** (about 85): the recorder wraps each job spec's `perform` the same way (state before, state after, calls,
  mails), and the replay runs the port's job on the same state.
- **Mail**: `tools/erb2pure.py` ports the templates; each mailer spec's delivery (subject, parts) is compared with the
  port's rendering of the same arguments.
- **Randomness, floats, text**: anything that must come out byte for byte the same uses the Ruby-compatible pieces in
  `lib/`: `rbrand` (Ruby's `Random`), `float` (Ruby's float printing), `norm`, `grapheme`, `emoji`, `color`, `case`,
  `search` (Postgres's unaccent and trigram rules), `tz`.
- **Time**: exchanges recorded under `travel_to` carry their instant; the replay gives the port the same `now` once
  `pure serve` can take a fixed clock for tests (a gap, below).

## 5. Proofs where Rails has only tests

Parity says the port does what Rails did on the recorded inputs. Pure can also say what it does on every input:
claims that every API route refuses a guest's write, that a user can only see a gym's private climbs when the gym
allows it, that no route answers 5xx (`examples/app`'s `app-no-5xx`). Writing these claims for the port, from Crux's
permission checks, turns "the same on these examples" into "never otherwise" for the properties that matter most.

## 6. Cutting over

A route moves to Pure only when its recorded exchanges are all **same** (or every difference is in the accepted
list with a reason), the e2e screens that use it pass against Pure, and its shadow difference rate is zero for two
weeks. Data moves once, by `pure load` with counts and hashes checked against Postgres, after a full rehearsal on a
copy. Rollback needs the reverse path, Pure's tables back to Postgres COPY, which does not exist yet.

## Gaps this found

- Request parameters: Crux's specs (and older clients) send form-encoded bodies; the port read JSON only, so
  `pinned=false` was ignored. Fixed with `framework/params.pure` (Rails' merge of query, form and JSON bodies, its
  boolean cast and `String#to_i`).
- A fixed clock for `pure serve` in tests, so recorded exchanges under `travel_to` replay at their instant.
- `pure export` (tables back to COPY) for a rollback after cutover.
- HTML bodies are compared by status only; the shell's boot props should be compared as JSON.
