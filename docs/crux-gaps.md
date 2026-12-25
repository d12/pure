# What Pure needs to host Crux

Crux (`d12/crux-app`, https://www.cruxapp.ca) is Nat's production Rails app and the reference app Pure must be able to host. This document inventories what Crux does for its users and the infrastructure behind it, says for each piece whether Pure supports it today, supports it by a different route, or is missing, and ranks the missing pieces. The bar is the **user-facing experience**: Rails internals, Postgres-specific features and Crux's own implementation choices may change freely as long as climbers, gym staff, coaches and parents see the same product.

`d12/crux-app` is read-only for this work: nothing here proposes changes to it.

Snapshot: Crux `main` and Pure `main` on 2026-12-13 (Pure at PR #71); the audit below ("Still missing, ranked") is from 2026-12-14, Pure at PR #144, after porting 112 of Crux's 844 routes. Status words: **yes** (Pure has it), **by another route** (Pure can deliver the same experience a different way, with only app or `lib/` code), **partial**, **missing**.

## Summary: the top gaps

| Rank | Gap | Why it blocks parity | Effort |
|---|---|---|---|
| 1 | ~~Static assets and the SPA shell~~ **done** (`docs/assets.md`) | The product *is* a React SPA (210k lines of TS, 72 screens) plus a PWA service worker; Pure cannot serve a JS/CSS bundle or `serviceworker.js` today | S–M |
| 2 | ~~Sign in with Google and Apple (OIDC)~~ **done** (`docs/signin.md`) | Crux has no passwords: every account signs in through Google or Apple, on the web and in the native shells | M |
| 3 | ~~Outgoing calls to URLs chosen at run time~~ **done** | `--endpoint NAME=public`: the request's `origin`, an address policy after non-blocking resolution, pinned IPs, per-host pools; `lib/webhooks.pure` (`docs/effects.md`) | M |
| 4 | ~~Push notifications (Web Push + FCM)~~ **done** | P-256 ECDH/ES256 and RS256 in `src/crypto.c`; `lib/webpush.pure` (RFC 8291/8292), `lib/fcm.pure` with `--sign NAME=gcp-sa:FILE` (`docs/effects.md`) | M |
| 5 | ~~Payments: Stripe~~ **done** (`docs/payments.md`) | `lib/stripe.pure`: Checkout, subscriptions, payment links, prices, invoices, billing portal, Connect accounts/onboarding/charges/disputes/refunds/fees; verified webhooks, events fetched again and applied once | M |
| 6 | ~~Time zones and i18n~~ **done** (`docs/time.md`, `docs/i18n.md`) | `lib/time.pure`, `lib/tz.pure` (pinned tz database), `framework/i18n.pure` (catalogs, plurals, locales); the Pure screens of Crux show its 10 languages from Crux's own translation files | M |
| 7 | ~~Transactional email over Postmark, HTML and translated~~ **done** (`docs/mail.md`) | `lib/postmark.pure`, `framework/email.pure` (HTML + derived text, translated markup, unsubscribe, suppression); `tools/erb2pure.py` ports 98 of Crux's 99 HTML templates to Pure that type-checks | S–M |
| 8 | ~~Search: accent- and case-insensitive fuzzy matching~~ **done** (`docs/search.md`) | `(search IX scope... fields...)` in tables: Postgres's unaccent rules + Unicode lowercase as a pinned table, trigram postings, Crux's five rank tiers, every-word search, pg_trgm similarity | M |
| 9 | ~~Encrypted fields~~ **done** (`docs/encryption.md`) | `(encrypted KEY f...)` in tables: AES-256-GCM under a runtime-held key, bound to table, field and row; key rotation with `T.stale`/`T.reencrypt` | S |
| 10 | ~~Aggregates: leaderboards, analytics, progress~~ **done** (rollups, `docs/tables.md`) | Gym analytics, community leaderboards, competition scoring, user progress pyramids are SQL `GROUP BY`s over large tables; Pure has keyset ranges and ranks, not aggregation | M–L (mostly app design) |
| 11 | ~~Postgres → Pure data import~~ **done** (`docs/import.md`) | `tools/railsschema.py` writes tables and row functions for all 189 tables; `pure load` saves COPY output through them, decrypting Lockbox columns; `T.valid` at the end | M |
| 12 | Admin surfaces | ActiveAdmin (40 resources + custom dashboards), `bin/prod-admin` operations; staff-facing, not climber-facing | L |

Already on Pure's Rails-parity list (`docs/dogfood.md`) and needed by Crux at scale: a **route table form** (Crux has 849 routes; `framework/route.pure` now matches them, see "Porting"), **derived JSON encoders** (about 200 Blueprint serializers, with generated TypeScript types; the port generates its shapes from those types, see "Porting"), **logging and error reporting** (Sentry), **rate limiting and CORS** (Rack::Attack, the public API). Those are ranked there; this document does not repeat their design.

Effort: **S** about one PR, **M** two or three, **L** many.

## What Crux is

- A Rails 8.1 monolith on one EC2 instance with RDS Postgres 17 and Redis, Sidekiq for jobs, Postmark for mail, Cloudflare in front (Images, Stream, R2, Workers).
- 135k lines of Ruby, 210k lines of TypeScript/TSX, 189 tables (523 migrations), 849 routes, about 85 Sidekiq jobs on a cron schedule.
- Surfaces, by who sees them:
  - **Climbers** (the React SPA at `/app`, also wrapped as iOS and Android apps): gyms, walls, climbs (official, custom on photo walls, drafts), sends and attempts, sessions, comments and replies with photos and beta videos, fist bumps, climb lists, tags, foot rules, notifications, settings, offline mode, progress stats, community leaderboards, competitions (registration, scorecards, live leaderboards), Patreon supporter perks, data export, account deletion.
  - **Teams** (youth climbing teams, inside the SPA): rosters, guardians and child profiles, invitations, registration with questions and fees, waivers with signatures, events and RSVPs with slots, attendance, assignments and training logs, announcements with acknowledgements, chat and conversations with images, resources and files, medical info, dues with online payment (Stripe Connect), reminders, calendar feeds (ICS), CSV/ZIP exports, roster import.
  - **Gym staff**: gym settings and info page, walls and wall changes (setting/unsetting), hold scanning (photo → hold masks by the ML hold server), grades and grade schemes, admins and roles, posters and social media images, analytics, climb imports from other climbing apps, webhooks and API keys, plan upgrades and payment.
  - **Visitors**: a server-rendered marketing site (36 ERB pages: gyms, climbers, home walls, competitions, teams, articles, press, gym directory by country and city, contact form with a bot check), sitemaps, SEO meta for app URLs.
  - **Developers**: a public REST API (`/api/v1`, bearer API keys, CORS) and signed outgoing webhooks.
  - **Nat and site staff**: ActiveAdmin at `/site_admin`, custom dashboards (north star, MRR, social, beta videos), `bin/prod-admin` operations, gym claim and gym request queues, sales/outreach email, ads.
- Real-time updates are **polling** (TanStack Query `refetchInterval`): there is no ActionCable or WebSocket in Crux.

## Inventory, feature by feature

### Serving the app

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| React SPA built by rspack/Shakapacker, fingerprinted JS/CSS, compressed, immutable cache headers | `--files`, `out-blob`, `framework/assets.pure` | **yes** (`docs/assets.md`) | The JS toolchain stays as it is; Pure only has to serve its output. A framework `static` handler over files listed at startup (content hash in the name, precompressed `.br`/`.gz`, `cache-control: immutable`), with the bytes read from blobs or a read-only mapping in the host. |
| `app#*` controllers: server-rendered HTML shell per SPA URL with SEO title/description/OG tags, hreflang, JSON boot context (current user, gym, flags) | `framework/html.pure`, `lib/json.pure` | **yes** (after gap 1) | Per-URL meta needs DB reads, which handlers have. |
| Service worker, web manifest, offline page, offline sync endpoints (`climb_sync_state`, gym sync lists) | `assets.alias` (service worker at the root, no-cache), manifest content type; sync endpoints: ordinary JSON handlers | **yes** | |
| Marketing site, 36 ERB pages, gym directory pages | `framework/html.pure` | **yes** | Volume of templates argues for the template form in `docs/dogfood.md` rank 3. |
| Sitemaps (XML, paged), `robots`, redirects, slug redirects that follow renames and merges | bytes building, `http.redirect`, tables | **yes** | |
| 849 routes, locale-prefixed scopes, route constraints | hand-written `classify` | **partial** | Route table form: `docs/dogfood.md` rank 8. |
| Health check `/up`, uptime monitor | `--health-port` | **yes** | |
| Rate limits per IP, per user, per API key (Rack::Attack, 429) | none; the input record has no peer address | **missing** | Behind Cloudflare/ALB the client IP is a header, so no core change is strictly needed; counters in worker memory or the db. `docs/dogfood.md` rank 16. |
| CORS for the public API, preflight `OPTIONS` | by hand | **by another route** | A framework helper. |
| Request body limits | host limits, spooling | **yes** | |

### Accounts and auth

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| Sign in with Google and Apple (OmniAuth 2): redirect with state, code exchange, ID token check; Apple's client secret is an ES256 JWT Crux signs | `lib/jwt.pure` over `(sig-verify ...)`, `framework/oidc.pure`, `(sign "apple" ...)` for the client secret | **yes** (`docs/signin.md`, `examples/signin.pure`) | Needs: JWT verify against a JWKS (RS256, ES256) as a primitive; ES256 signing with a runtime-held key (`--key`-style, like `mac`), so the key never becomes a value; Google/Apple token contracts. |
| Native app sign-in (app sign-in tokens handed from the browser to the shell) | signed tokens via `mac` | **yes** | |
| Cookie sessions (Devise), guest user, sign-out | `framework/session.pure` signed sessions, CSRF | **yes** | |
| Public API bearer keys, per-key scopes | tables + lookup by hash | **yes** | |
| Permissions checked per action (gym admin roles, team roles, guardianship) | app code; proofs can state "only X reaches Y" | **yes** | A place where Pure is stronger: authorization claims per route. |
| Account deletion with a grace period, data purge jobs | jobs + tables | **yes** | No cascades: deletion code must walk every table by hand (`docs/tables.md`, foreign keys missing). |
| Bot check on public forms (Cloudflare Turnstile) | `lib/turnstile.pure` contract, `--sign NAME=form:secret:ENV` | **yes** | `examples/turnstile.pure`; checked live against Cloudflare's test keys. |

### Data

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| 189 Postgres tables, associations, validations, unique indexes | typed tables, indexes, `(check ...)` | **partial** | No foreign keys or cascades; ints as keys (slugs via unique index). Fine for parity, more app code. |
| Schema migrations | `(migration ...)`, `pure migrate` | **partial** | One transaction bounded to about 1M rows written; Crux's sends, attempts and notifications tables will need batched migrations (`docs/tables.md`). |
| Aggregates: `GROUP BY`, `COUNT DISTINCT`, window functions, `groupdate` by day/week in a time zone (gym analytics, MRR, leaderboards, competition standings, user progress, busy-hours heatmaps) | `(rollup NAME (by f...) (sum g...) (order x))` in tables: counts and sums per group kept in step by `save`/`del`, ordered leaderboards with `top` and `place`, day ranges and totals (`examples/rollup.pure`) | **yes** (gap 10) | Rolling windows sum daily groups in the app; `COUNT DISTINCT` needs a table of the distinct pairs; heavy one-off reports stay jobs. |
| Fuzzy search: `unaccent`, `lower`, trigram `similarity`, `ILIKE` (gyms by name and city, climbs by name or setter, users, team messages, admin search) | `lib/search.pure` (fold from Postgres's `unaccent.rules`, pinned in `lib/folddata.pure`), `(search ...)` in tables: `hits`/`find`/`count` ranked like the gym picker, `words`, `similar` | **yes** (`docs/search.md`) | Queries of 1-2 bytes match word starts only; punctuation is ignored everywhere, not only in the gym picker. `examples/search.pure` reproduces each of Crux's searches. |
| Large JSON columns (hold masks, render specs) | bytes values, blobs | **yes** | Big values belong in blobs. |
| Encrypted columns (Lockbox: medical info, Patreon/ads OAuth tokens, user fields) | `(encrypted KEY f...)` in tables, `encrypt`/`decrypt` with `--key` | **yes** (`docs/encryption.md`) | No blind indexes needed (Crux queries no encrypted column). The 4 KB padding of the medical payload is the app's. |
| Idempotency keys for API writes | tables | **yes** | |
| Redis (Sidekiq, cache, rate limits) | the db, `(cached ...)` | **by another route** | Nothing user-visible depends on Redis itself. |
| Backups to R2, restore drills, backup alerts | `pure backup` + S3 contract (R2 is S3-compatible, region `auto`) | **yes** | |
| Moving the live data | `tools/railsschema.py`, `pure load`, `lib/pgcopy.pure`, `lib/lockbox.pure` | **yes** (`docs/import.md`) | Generated tables are a starting point (expression indexes, checks, rollups and search are the app's). Counts and input SHA-256 to compare with Postgres; `T.valid` at the end. |

### Files, images and video

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| Photos: Cloudflare Images direct uploads (the server asks the API for one-time upload URLs, a pool refilled by a job), delivery with variants from `imagedelivery.net` | contracts with bearer auth | **by another route** | A `lib/cloudflare.pure` contract; the browser keeps uploading straight to Cloudflare, and Cloudflare keeps making variants, so Pure needs no image codec. |
| Beta videos: Cloudflare Stream, tus direct uploads, HLS playback, a signed processing webhook (HMAC-SHA256 over `time.body`) | contracts; `mac` with a `--key` holding the webhook secret; `bytes.ct-eq` | **by another route** | |
| R2 objects: team resource files, data exports, posters | `framework/storage.pure` over the S3 contract, presigned links | **yes** | Point the S3 endpoint at R2. |
| Server-side image work (libvips thumbnails of imported photos, dimensions) | `storage.pure` sniffs type and size; no decoder | **by another route** | Send imports through Cloudflare Images too. |
| Climb images, posters and social images rendered by Cloudflare Workers (`climb-renderer`, `gym-media-renderer`) behind HMAC-signed URLs; PDFs via Cloudflare Browser Rendering | `mac`, contracts | **yes** | The Workers stay as they are. |
| QR codes on posters (SVG) | none | **missing** (small) | A QR encoder in `lib/` (Reed–Solomon over GF(256), masks), about a day. |
| ZIP archives (data exports, team exports), CSV export and import, ICS calendar feeds | bytes | **partial** | CSV and ICS are text: `lib/` helpers. ZIP needs CRC-32 and the archive layout; stored (uncompressed) entries are enough at first, deflate later. |
| Upload size and type checks | spooling, multipart, sniffing | **yes** | |

### Background work

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| About 85 Sidekiq jobs: notifications, imports, exports, billing sync, retention purges, MRR, analytics collection | `lib/jobs.pure` durable queue, retries, dead set, typed kinds | **yes** | Jobs that sweep big tables must work in batches with a cursor (one transaction is arena-bounded). |
| Cron schedule (`config/aws_schedule.cron`: every 10 min, hourly, daily at fixed UTC times) | recurring jobs with cron-style slots | **yes** | |
| Calls to the ML hold server (Python, GPU: hold prediction, hold scan tries, beta video, gym type classifier) | contracts | **by another route** | The hold server stays a separate service. |
| Polling external systems (Patreon sync, imports from other climbing apps, Stripe dues sync, Postmark suppressions) | contracts in jobs | **yes** | Patreon's per-user tokens go out as the program's own `authorization` header. |

### Messages to people

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| Transactional mail through Postmark: 167 templates (99 HTML, 68 text; layouts, translated), unsubscribe links, bounce and suppression webhooks, open tracking | `lib/postmark.pure` (send, batch, webhook events), `framework/email.pure` (layout, `email.rich` for translated markup, `email.text-of` for the text part, signed one-click unsubscribe, per-stream suppression, at-most-once jobs), `tools/erb2pure.py` | **yes** (gap 7 done) | `docs/mail.md`. The porting tool turns 98 of the 99 HTML templates and all their translations into Pure that type-checks (931 generated tests pass); Ruby logic it cannot translate (partials, loops, helpers: 303 places) becomes named arguments for the mailer to supply. The 68 text templates are not needed: the text part is derived from the HTML. |
| Web Push (VAPID) to browsers and the Android PWA | `lib/webpush.pure` over a public endpoint, `(sign "vapid" ...)` | **yes** | RFC 8291 example reproduced byte for byte; `tests/push.sh`. |
| FCM for the iOS/Android shells | `lib/fcm.pure`, `--sign NAME=gcp-sa:FILE` | **yes** | The runtime signs the service account's RS256 JWT and holds the token. |
| In-app notifications list, unread counts | tables | **yes** | |
| Signed outgoing webhooks to URLs users register (with an SSRF guard that pins the resolved IP), test deliveries, retries | `lib/webhooks.pure` over `--endpoint NAME=public` | **yes** | Same `t=,v1=` HMAC scheme and blocked ranges as Crux; a test delivery is an ordinary job. |
| Discord announcements | contract | **by another route** | |
| Live screens (competition leaderboard display, chat, dues status) refresh by polling | plain GET handlers; `(cached ...)`, ETags | **yes** | Pure's push (`docs/live.md`) could replace polling later; not needed for parity. |

### Money

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| Stripe: Checkout sessions, payment links, subscriptions, prices and coupons, invoices, billing portal, trials | `lib/stripe.pure`: `stripe.read`/`stripe.write` contracts, sealed form params with nested keys, idempotency keys kept across retries (`stripe.again`), typed readers | **yes** (gap 5 done) | `docs/payments.md`, `examples/billing.pure`, `tests/billing.sh`. A Checkout redirect is a job plus a poll, because request flows cannot take a `db` yet (below). |
| Stripe webhooks: signature `t=..,v1=HMAC-SHA256(secret, t.body)`, tolerance window, event dedup | `stripe.verify` (`--key stripe-webhook=FILE`), sealed `stripe.hook` and `stripe.event`, `stripe.seen`/`stripe.mark` | **yes** | Crux's scheme: verify, keep only the id, fetch the event from Stripe, apply it once. Proved: an unverified webhook changes nothing; an applied event applies as nothing again. |
| Stripe Connect for team dues: connected accounts, onboarding links, payouts, Connect webhooks | `lib/stripe.pure` with the `stripe-account` field: accounts, account links and sessions, charges, disputes, refunds, application fees, events per account | **yes** | Dues' Pay now locks charges while it creates the session: that wants a request flow with a `db` (not built), or the job-and-poll shape `examples/billing.pure` uses. |
| Patreon: OAuth connect per user, campaign webhook signed with **HMAC-MD5** | `hmac-md5` (AWS-LC, in-tree oracle), `webhooks.patreon-ok` | **yes** | Per-user tokens work (gap 3 done). |
| Currency rates (Bank of Canada) for MRR | contract | **by another route** | |
| iOS App Store rules (no selling in the iOS app) | client-side | **yes** | Frontend logic, unchanged. |

### Language, places and time

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| 10 languages (en, fr, nl, es, pt, it, fi, cs, vi, de): locale URLs, `Accept-Language`, per-user and per-gym language, i18n-js for the SPA, pluralisation, translated emails | `framework/i18n.pure`, `lib/time.pure` | **yes** (gap 6) | SPA strings stay JSON files served as static assets (gap 1). |
| Per-gym time zones: a session is the climber's day at the gym, analytics by local day/week, team events and reminders | `lib/tz.pure` | **yes** | Grouping by local day or week (groupdate) is a rollup keyed by the local date the app computes. |
| IP → country (db-ip/MaxMind MMDB) for language and pricing hints | `lib/mmdb.pure` | **done** | `mmdb.country` over the file's bytes (or the country header Cloudflare already sends). |
| User-agent parsing (`browser` gem) for install hints | bytes | **by another route** | A few prefix checks. |
| Emoji validation, mentions, rich text (Lexical, rendered in the browser) | bytes, `bytes.utf8-ok` | **yes** | |

### Staff and operations

| Crux uses | Pure today | Status | Notes |
|---|---|---|---|
| ActiveAdmin: 40 resources (index/filter/show/edit), batch actions, custom dashboards with charts (north star, MRR, funnel, social, beta videos) | `tools/admingen.py` + `framework/admin.pure` | **partial** | Generated from table declarations (`docs/admin.md`): list with filters by index, show with references both ways, new/edit/delete through the table's checks, every write audited; encrypted fields masked with an audited reveal, search boxes over `(search ...)` indexes, batch actions (all or nothing), a dashboard of the app's figures. Still open: charts on the dashboard. |
| Gym admin portal (`/admin/:gym`, its own React pack) | static assets + JSON handlers | **yes** after gap 1 | |
| `bin/prod-admin` operations and `rails console` against production | `pure run` on fixtures | **partial** | Read-only: `pure query FILES --db DIR` (`docs/query.md`), and SQL with `pure sql` (`docs/sql.md`). Still open: operations as audited Pure entries run in one transaction. |
| Error reporting (Sentry), request logs (lograge → CloudWatch) | none | **missing** | `docs/dogfood.md` rank 9. |
| Back office integrations: Gmail outreach (sending and reading mailboxes), Google/Meta/Reddit/LinkedIn ads, Google Sheets, Instagram Graph, App Store Connect and Google Play (ES256/RS256 JWTs), PostGrid direct mail, Smarty, Hunter, Anthropic/OpenAI (translation tooling only) | `lib/gmail.pure`, contracts, OAuth refresh signer | **by another route** | Not user-facing. Each is a contract; the JWT-signed ones wait on the signing primitives from gaps 2 and 4. These can stay on a small Rails or script sidecar after the move. |
| Deployment: one EC2 instance, Cloudflare in front, deploy on merge | `deploy/` systemd units, `pure serve --reload` | **yes** | TLS stays with Cloudflare/the load balancer. |

## Still missing, ranked (audit of 2026-12-14)

The port is paused (Nat, 2026-12-14) at 112 of 844 routes ported and 79 answered by the SPA shell: the climber's core (sign-in, gyms, walls, climbs, sends, ratings, grade proposals, notes, comments, replies, fist bumps, activity feed, notifications, climb lists, leaderboards, setting climbs, walls, staff, gym details, settings, blocks, API keys, account deletion). What is not ported, by area of the 653 remaining routes: teams 273, site admin 45, marketing site and SEO 46, competitions 34, hold scans and wall photos 21, gym plans and billing 21, imports and exports 16, and 194 smaller climber and gym-staff endpoints. Nothing in those areas looked impossible; this list is what Pure itself (language, `lib/`, framework, db, host) does not support yet, or supports only partly, found by reading Crux's services, jobs, gems and controllers. Ranked by how much of the product each blocks, then by effort.

1. ~~**Request handlers that both write the db and call a service (core). M.**~~ Done: a request flow takes a `db` (`(def main ((d db) (ev E)) T ...)`, `docs/effects.md`, `examples/orders.pure`); each step commits, and its commit is durable before its call leaves. Crux does this in the request in several places a user waits on: Stripe Checkout and team dues "Pay now" (lock, create the session, answer its URL), Cloudflare Images upload URLs (a pool refilled by a job, but taken in the request), team message images (upload to Cloudflare, then save the row), link previews for team resources, gym claim and payment links. Today each must become a job plus a poll, which changes what the user sees (a spinner that polls) and doubles the endpoints.
2. ~~**Numbers with fractions and the maths on them (language + lib). M-L.**~~ **done** (`docs/float.md`): a `float` type (IEEE doubles, literals, arithmetic, sqrt, trig, exp/log/pow, Ruby's float printing), bit-identical on x86-64 and ARM64 because the elementary functions are in-tree (fdlibm algorithms, within 1 ulp) rather than libm; `lib/float.pure` has great-circle distance, rounding to places, Kahan sums, JSON.  Pure has 64-bit integers and exact decimals (`lib/decimal.pure`), no floating point and no `sqrt`/trig/`log` on fractions. Crux computes in floats in about 117 files: average ratings and relative difficulty (printed as Ruby prints a Float, which `crux-app-pure` imitates by hand), image focus points and crops, hold outlines and nearest-centre matching (`PhotoHoldMatcher`, `ClimbRenderSpec`), distances on the globe (`GymRegionPlaces`, the gym directory), the generated gym art (SVG topography with trigonometry), analytics ratios. Fixed-point helpers in `lib/` (sqrt, sin/cos/atan2, log/exp over scaled integers, Ruby-compatible float printing) would cover parity; a real float type is a language decision (determinism across ARM64/x86/Wasm, SMT encoding).
3. ~~**Logging, request logs and error reporting (host hook + framework). M.**~~ **done** (`docs/logging.md`): a `(log bytes)` field on any result, written once its answer is durable (`--log FILE`, `--log-rate N`), `--log-format FN` with the duration and peer, `http.access-line`; traps say why (`error`) and may take a db to record a report; `lib/errors.pure` keeps reports bounded and a `--tick` job delivers them through `lib/sentry.pure`. Sign-in event records are app code on the same pieces.
4. ~~**Client address, rate limits and CORS (host + framework). S-M.**~~ **done** (`docs/logging.md`): the input's `peer`, `lib/ip.pure` (v4/v6, CIDR), `ops.client-ip` behind trusted proxies (`x-forwarded-for`, `cf-connecting-ip`), `lib/ratelimit.pure` (per IP, account or key, proved never over the limit) with 429s, `framework/cors.pure`. IP-to-country: `lib/mmdb.pure`.
5. **Done for migrations: `(batch N)` (`docs/tables.md`, Batched migrations); `pure load` already commits in batches.** Was: **Big tables: batched migrations and sweeps (core + lib). M.** A migration, and any one transaction, is bounded by the arena to about a million rows written (`docs/tables.md`). Crux's sends, attempts, sessions, notifications and activity tables, and its backfill and retention jobs (`backfill_*`, `team_records_retention`, `idempotency_key_cleanup`), need migrations that commit every N rows from a cursor, with the old layout readable until the switch.
6. **Done: references and cascades (`(references ...)`, `(has ...)`, `docs/tables.md`).** Was: **References and cascades (tables). M.** No foreign keys or cascades. Account deletion (`AccountDeletion`), the team purges (`DeletedAccountPurge`, medical purge, records retention) and every `dependent: :destroy` must walk the related tables by hand; the port already does this for comments, replies, bumps, notices and list entries. A `(references T f)` clause generating the check, the cascade and a claim would remove a class of orphan bugs.
7. ~~**Compression and archives (lib). M.**~~ Done: `deflate`/`inflate`/`crc32` primitives and `lib/zip.pure` (gzip, zlib, ZIP read and write, ZIP64, archives written in pieces with `zip.add`/`zip.central`; `docs/compression.md`). Was: no deflate or inflate. Crux writes ZIP data exports (deflated entries, Zip64 when large) for climbers and gyms, imports rosters from `.xlsx` (a ZIP of XML), and serves gzip. Needed: inflate and deflate in `lib/` (stored entries work today with `lib/hash.pure`'s CRC-32), a streaming ZIP writer and reader.
8. ~~**XML and HTML reading (lib). S-M.**~~ Done: `lib/xml.pure` (tolerant XML/HTML tokenizer, attributes, text, entities, `xml.title`/`xml.meta`; `docs/xml.md`) and `examples/xlsx.pure` (a sheet as CSV). Was: `lib/codec.pure` reads one tag's text. Crux reads `.xlsx` sheets (shared strings, cells), Open Graph and `<title>` tags of pages coaches link (team resources), and gym websites for images. A small tolerant tokenizer for both is enough.
9. **Admin surfaces and production queries (framework + tool). L.** ActiveAdmin (40 resources, filters, batch actions, dashboards), `bin/prod-admin` operations and the read-only SQL endpoint agents use (`ReadOnlyQuery`; since then: `pure sql`, `docs/sql.md`) have no Pure counterpart. The admin generator is done (`tools/admingen.py`, `framework/admin.pure`, `docs/admin.md`: list, show, edit and delete screens from table declarations, each write with an audit entry in the same transaction); audited write operations are done too (`pure query --write ... --commit --why`, an audit entry in the same transaction); read-only queries over a snapshot are done (`pure query`, `docs/query.md`).
10. ~~**Cloudflare contracts (lib). S-M.**~~ Done: `lib/cloudflare.pure`, one contract `cf.call` (bearer token in the runtime) with builders for Images (direct-upload URLs, multipart uploads with metadata, originals, deletes), signed delivery URLs (`cf.signed-image-url`, the signing key under `--key`), Stream (direct and tus uploads, status, downloads, deletes) and its signed webhooks (`cf.stream-hook-ok`, replay window), Browser Rendering (PDF, JPEG); outcomes ok/missing/refused/unavailable/nonconforming, two claims proved. The pool of pre-made upload URLs is a table plus a job in the app. Was: Images (direct-upload URL pool, signed URLs, private images for team messages, deletes), Stream (tus uploads, status polling, signed webhook), R2 (S3 contract works), Browser Rendering (PDF posters). Each is a contract like `lib/stripe.pure`; none needs the core.
11. ~~**Canonical JSON (lib). S.**~~ Done: `json.canonical` (RFC 8785, matches Node on 300 random documents; `docs/web.md`). Was: Climb image URLs for the renderer Worker sign the render spec as canonical JSON (sorted keys); `lib/json.pure` has no canonical form, so the port cannot sign them yet.
12. **Smaller pieces, about a day each (lib):** ~~QR codes for posters~~ (done: `lib/qr.pure`), ~~HMAC-MD5 for Patreon's webhook signature~~ (done: `md5`, `hmac-md5`, `sha1`, `hmac-sha1` on the foreign boundary, `webhooks.patreon-ok`), ~~an MMDB reader for IP-to-country~~ (done: `lib/mmdb.pure`), ~~ICS calendar feeds for teams~~ (done: `lib/ics.pure`), ~~an image metadata stripper and dimension reader~~ (done: `lib/image.pure`), ~~a Turnstile contract~~ (done: `lib/turnstile.pure`), ~~SVG builders for posters and gym art~~ (done: `lib/svg.pure`, `examples/poster.pure`).

### Second pass (2026-12-14, evening)

Every item of the ranked list above is done except the admin dashboard's charts. Reading Crux again for what it does with text, colours and routing found these, ranked the same way:

1. **Unicode normalization (lib). S-M.** **Done:** `lib/norm.pure` (`norm.nfc`, `nfd`, `nfkc`, `nfkd`, `strip-marks`, `ascii`) from `tools/normgen.py`, byte-identical to Python on NormalizationTest.txt plus 20,000 random strings (`tests/unicode.py`). Crux normalizes in 10 places: team and competition slugs (NFKD, drop non-ASCII), ZIP entry names (NFC), supporter names (NFKC), roster import column matching (NFKC), gym country matching (NFKD without marks), gym art initials (NFC).
2. **Grapheme clusters and emoji (lib). S-M.** **Done:** `lib/grapheme.pure` (UAX #29, every GraphemeBreakTest.txt case) and `lib/emoji.pure` (`emoji.first`, `all`, `only`, `strip`, `count`; what the unicode-emoji gem's `REGEX` finds, checked on every line of emoji-test.txt). Crux keeps the first emoji of a climb list's icon and falls back to 📝.
3. **Regular expressions with Ruby's semantics (lib). M.** `lib/regex.pure` is POSIX leftmost-longest over bytes, at most 63 atoms, without lazy quantifiers, lookaround, `\b`, `\A`/`\z` or Unicode classes. Crux has about 155 Ruby files with regexes: 224 anchored with `\A`/`\z`, 14 lazy, 28 with lookaround (the team announcement Markdown, supporter-name checks), 11 with `\p{L}`/`\p{N}`/`\p{Lu}`, 18 with `\b`. A port that keeps behaviour needs the same matches (leftmost-first, as Ruby and JavaScript), so this matters more for parity than for features. **Done:** `lib/rx.pure`, a backtracking machine over code points with an explicit stack and a step budget (so it always ends): leftmost-first alternation, greedy, lazy and possessive quantifiers, counted repeats, named groups, backreferences, lookahead, lookbehind of any length, atomic groups, `\A \z \Z \b \B \G`, line anchors, `(?imx-imx)` flags, `\p{...}` and POSIX brackets from `lib/ucatdata.pure` (`tools/ucatgen.py`, Unicode 15.0 as in Ruby 3.3), Ruby's ASCII `\d \w \s \h`, simple case folding; `rx.match`, `test`, `named`, `all`, `count`, `gsub` and `sub` with `\1`/`\k<name>`. `tests/rx.rb` checks it against Ruby: 100 classes on every code point and `\b`'s word characters all agree, and 16,000 random patterns on random texts agree on the first match's group spans and the scan count except 3, all captures set by empty iterations of nested quantified groups. Not done: Ruby's multi-character case folds (`/ß/i` matching "ss"), `&&` in classes, `\K \R \X \g<name>`. Speed: 1 MB of log lines scanned for e-mail addresses in 0.14 s, Ruby 0.02 s.
4. **Colours and Ruby's seeded `Random` (lib). S.** **Done:** `lib/color.pure` (hex, the color gem's HSL to RGB exactly, WCAG luminance, contrast, the text colour for a team's accent as `TeamEmailHelper` picks it) and `lib/rbrand.pure`: Ruby's `Random` draw for draw. Crux seeds `Random.new(...)` for the generated gym art (`GymDefaultArt`), poster demo climbs (`GymMedia`), competition demo data and game rolls; a port must draw the same pictures and data for the same seeds, so the generator, its seeding and `rand`/`rand(n)`/ranges/`shuffle`/`sample` are Ruby's (`tests/rbrand.rb`: 2,547 draws over 400 seeds identical).
5. **A route table (framework). M.** Dispatch is a chain of `if (route.get ...)` across files; the order matters silently and a new file edits the previous one's fallthrough (found while porting, above).
6. **Charts on the admin dashboard (framework). S.** **Done:** `lib/chart.pure` (bar and line charts as SVG) and `admin.chart-of` on the dashboard (`docs/admin.md`). Crux's site-admin dashboards (north star, MRR, funnel) are line and bar charts.
7. **Showing that the port behaves the same (tools). M-L.** Nat (2026-12-14): the port needs high confidence that the app behaves the same, front end and back end. **Started** in `docs/porting-equivalence.md` (`tools/railsrecord.rb`, `tools/replay.py`); this pass added Rails' parameter reading (item 8) and the whole-suite recording numbers there.
8. **Rails' request parameters (framework). S.** Found by the first replay: Crux's specs send form-encoded bodies (`pinned=false`), the port read only JSON, so it pinned where Rails unpinned. **Done:** `framework/params.pure` (query, form, multipart and JSON merged as Rails does, ActiveModel's boolean cast, Ruby's `String#to_i`); `crux-app-pure`'s `body-*` helpers use it.

What writing 112 routes found about the language itself, for the hardening track:

| Found | Effect | Fix |
|---|---|---|
| Definition names are global across every loaded file | Collisions between app files (`chars`, `mine`, `abs`) caught only at load; libraries prefix by hand (`json.`, `bytes.`) | **Done:** `(module P)` per file, `.x` for its own names, every definition in it inside `P` (`docs/modules.md`) |
| Parenthesis mistakes in long nested forms | The commonest error while porting; a script that checks balance per top-level form found them faster than the compiler | **Done:** the reader stops at a `(` in column 0 inside an open form and names the unclosed form and its line (`docs/design.md`) |
| Dispatch is a chain of `if (route.get ...)` across files (`api` → `climb-extras` → ... → `profile-calls`) | Each new file edits the previous one's fallthrough; order matters silently | The route table form (`docs/dogfood.md` rank 8) |
| Optional ints share a sentinel (`json.none`, `pg.none` = MIN) with real values | A nullable count or id can be confused with a value; easy to print `null` where Crux prints 0 | **Done for tables:** `(f option<int>)` and `(f option<bytes>)` fields (`docs/tables.md`, Optional fields). The generators take `--options` (`tools/railsschema.py`: nullable columns; `tools/tsshapes.py`: nullable or optional scalars, encoded as `null` or left out). Indexes and unique indexes take optional fields (none sorts first; a unique index lets many rows hold none, as Postgres does), so `--options` keeps nullable indexed columns optional too. Still open: regenerating `crux-app-pure` with it |
| `COUNT(DISTINCT ...)` (climbers at a gym, setters' distinct senders) | Needs a side table of distinct pairs kept by hand | **Done:** `(distinct g)` in a rollup (`docs/tables.md`, Distinct counts) |
| Tests answer only pass or fail | Debugging a failing `and` chain means a separate `pure run` | **Done:** `pure test` and `pure watch` print the failing conjunct and its operands' values (`docs/design.md`, Why a test failed) |

## Missing pieces, ranked (2026-12-13)

Ranked by how much of the user-facing product each one blocks, then by effort. "Core" means `src/`, "lib" `lib/`, "framework" `framework/`; core changes keep to the language/framework line in `docs/architecture.md`.

1. **Static assets (framework, small host hook). S–M.** Serve a manifest of fingerprinted files with precompressed variants, `immutable` caching, `serviceworker.js` and `site.webmanifest` at fixed paths, and the HTML shell. The bytes should not pass through the arena per request: a host hook that maps a directory read-only at startup (or blobs, which already exist) and lets the framework answer with a reference. Unblocks the SPA, the gym admin pack, offline mode and the marketing site's CSS.
2. **Sign-in with Google and Apple (core primitives + framework). M.** Core: `jwt-verify` against keys fetched from a JWKS endpoint (RS256, ES256; verification already exists in `src/crypto.c`), and ECDSA P-256 signing with a runtime-held key (Apple's client secret). Framework: the OIDC redirect/callback flow with state and nonce in the signed session.
3. **Done:** outgoing calls to run-time URLs (core). M. A contract variant whose request names its host: resolution off the event loop, refusal of private and link-local addresses after resolution (Crux pins the resolved IP for the same reason), per-host connection pools with limits. Needed by Web Push, user webhooks and Patreon.
4. **Done:** push notifications (core crypto + lib). M. P-256 ECDH, ECDSA signing (shared with 2), RSA PKCS#1 v1.5 signing for Google service accounts, then `lib/webpush.pure` (RFC 8291/8292) and an FCM contract.
5. **Done:** Stripe (lib). M. `lib/stripe.pure`, `docs/payments.md`. Left: request flows that take a `db`, so a handler can create a Checkout Session and answer with its URL in one request (today: a job and a poll).
6. **Done:** time zones and i18n (`docs/time.md`, `docs/i18n.md`).
7. **Done:** Postmark and HTML mail (lib + framework). S–M. `lib/postmark.pure`, `framework/email.pure`, `tools/erb2pure.py`, `docs/mail.md`. Left: hand-porting the Ruby the tool turns into arguments (303 places in 84 templates), and open/click tracking reports.
8. **Done:** search (lib + tables). M. `lib/search.pure`, `lib/folddata.pure` from `tools/foldgen.py`, the `(search ...)` table clause (`docs/search.md`).
9. **Done:** encrypted fields (core primitive + tables). `encrypt`/`decrypt` (AES-256-GCM, synthetic nonce, runtime-held key, rotation), `(encrypted KEY f...)` (`docs/encryption.md`).
10. **Done:** rollups for aggregates (tables). `(rollup ...)` with counts, sums and ordered leaderboards, checked against the rows by `T.valid` (`docs/tables.md`, Rollups).
11. **Done:** Postgres import (tool + lib). `tools/railsschema.py`, `pure load`, Lockbox decryption at load (`docs/import.md`).
12. **Admin generator (framework). Done** (`docs/admin.md`): screens from table declarations with audited writes, masked encrypted fields with audited reveals, search boxes, batch actions and a dashboard; charts remain.

Smaller pieces, each about a day: QR codes, ZIP (stored entries), CSV and ICS helpers, HMAC-MD5 for Patreon, an MMDB reader, a Turnstile contract, Cloudflare Images/Stream contracts, CORS helper.

## Porting: what the port itself found

The port has started (`crux-app-pure/`, 2026-12-14): Crux's tables and serializer shapes generated from its repository, sign-in, the SPA shell and the climber's first screens (gym search, gym, walls, climbs list, climb, send, follow). `crux-app-pure/ROUTES.md` tracks every route. Writing it found these gaps, smallest first:

| Gap | Status | Notes |
|---|---|---|
| Updating one field of a wide record (`users` has 62 columns, `SerializedClimb` 55 fields) meant restating every field | **done**: `(with R e (field v)...)` (`examples/with.pure`) | Desugars to `let` + `new` at load, like `(zero R)`; nothing new for types, codegen or proofs. |
| A new row's NULLs and column defaults (`(zero users)` gives 0 where Postgres gives NULL, `false` where Crux's default is `true`) | **done**: `T.blank` from `tools/railsschema.py` | Column defaults from `db/schema.rb`, `pg.none` for nullable ints, `""` for strings. |
| JSON in the front end's shapes (about 190 serializer types) | **done**: `tools/tsshapes.py` → `S.T`, `S.T.default`, `S.T.fields`, `S.T.json` | Nullable ints use `json.none`, nullable strings `""`; optional fields are left out when null. Replaces "derived JSON encoders" for Crux: the shapes come from the types the front end already compiles against. |
| Matching 850 routes with `:params` and `*globs` | **done**: `framework/route.pure` | `route.get q "/api/climbs/:id"`, `route.seg`, `route.id`, `route.rest`. Routes are tried in `routes.rb` order; `crux-app-pure/routes.py` reads them back for the checklist. |
| Six parameters per function | **done** (language, PR #105) | A `def` with more parameters takes parameters 6 on in a generated record `NAME%args`, built at each call (`examples/wide.pure`); one small block per call, and such a definition needs a restart rather than a live edit. |
| Numbers with fractions in JSON (ratings, image focus points, relative difficulty) | **done** (lib and shapes) | `json.num-at`/`json.get-num` read a number as written, `dec.parse-num` (lib/decimal.pure) makes it an exact decimal (exponents too; refused past 18 significant digits), `json.num (dec.format x)` writes one. `tools/tsshapes.py --dec IFACE.FIELD` makes such a shape field a `dec` (nullable or optional: `option<dec>`, none is null), written with `dec.format`. |
| Counting distinct climbers at a gym (`numberOfClimbers`: users who sent there or visited) | open (app) | A table keyed by (gym, user), kept by the send and visit handlers, rolled up per gym (`docs/tables.md`, "Not covered"). |
| Climb images drawn by Crux's renderer Worker | open (lib + app) | The URL carries SHA-256 of the drawing code's version, the photo and the render spec as canonical JSON (keys sorted), signed with HMAC; `lib/json.pure` has no canonical form yet. Until then the port gives Cloudflare Images URLs and the app draws climbs from `render_spec` itself. |
| Running the real React build against the port | **done** (2026-12-14) | Crux's packs built once with Rspack (outside this repository), served with `--files`, driven in Chromium with Playwright: sign in (`/dev/sign_in/:id`, development only), search and pick a gym, gym home, climbs list, climb page, log a send. Every API call those screens make answers 200. Found: the send dialog posts `Date#toDateString` (`time.parse-date-string`), guest GETs were refused after the write gate. |
| Images in development | open (app) | Climb and wall images point at the Cloudflare Images account in production; the port needs the account hash as a setting and a placeholder in development. |

## What does not need to change

- **The frontend.** React, TanStack Query, MUI, Lexical, i18next and the native shells keep working against the same JSON API; only the server behind them changes. Generated TypeScript types would come from Pure's record types instead of Blueprints.
- **Separate services.** The ML hold server (Python), the Cloudflare Workers (climb renderer, gym media renderer, uptime monitor, static assets) and the docs site stay as they are; Pure calls them through contracts and signs their URLs with `mac`.
- **Real time.** Crux polls; Pure answers polls as ordinary GETs, with ETags. Push over WebSockets is available if it is ever wanted.
- **Redis, Sidekiq, Devise, ActiveRecord specifics, Postgres extensions.** Replaced by the db, `lib/jobs.pure`, `framework/session.pure` and typed tables, with no change users can see.
