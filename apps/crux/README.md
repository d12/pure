# Crux on Pure

Status: started. A port of Crux (`d12/crux-app`, read-only) to Pure, so the same React app, iOS and Android shells and users can run on a Pure server. The bar is the user-facing experience (`docs/crux-gaps.md`): Crux's front end is used as it is, and the server answers the pages and JSON it asks for in the shapes its TypeScript types name. [`ROUTES.md`](ROUTES.md) lists all of Crux's routes and which are ported.

It is an app on the two layers below it, like `examples/app/feed.pure`: the language and `lib/` (tables, JSON, search, time), and the web framework in `framework/` (HTTP, sessions, sign-in, static files, routes). Nothing here is in the core.

## Files

| File | What | Made by |
|---|---|---|
| `schema.pure`, `schema.sh` | Crux's tables (from `db/schema.rb`), with the indexes, search index and rollup the port's queries need; row loaders and the export script for `pure load` (`docs/import.md`) | `gen.sh` (`tools/railsschema.py --clause`) |
| `apierrors.pure` | The API's error messages in Crux's 10 languages (`api_errors/*.yml`): `api-error` and `not-found` in `crux.pure` answer in the user's language (cookie `preferred_app_language`, then the user's locale) | `apierrors.py` |
| `shapes.pure` | The JSON the React app expects: one record, default and encoder per serializer type (`app/javascript/types/serializers.generated.ts`) | `gen.sh` (`tools/tsshapes.py`) |
| `crux.pure` | The app: routing, the SPA shell and its boot props, sign-in, the API handlers | by hand |
| `test.pure` | A small gym, two climbers and requests through `handle` as the React app makes them | by hand |
| `crux.conf` | Settings for `pure serve --config` | by hand |
| `replay.pure` | The adapter `tools/replay.py` calls: a request recorded from Crux's request specs, replayed through `handle` as the recorded user (`docs/porting-equivalence.md`) | by hand |
| `routes.py`, `ROUTES.md` | The route checklist, from `config/routes.rb` and the routes `crux.pure` matches | `python3 apps/crux/routes.py` |

Regenerate the generated files after Crux's schema or serializers change: `sh apps/crux/gen.sh` (`CRUX=path/to/crux-app`, default `../crux-app`).

## Running it

```
L="lib/bytes.pure lib/ints.pure lib/list.pure lib/codec.pure lib/time.pure lib/tzdata.pure lib/tz.pure lib/table.pure lib/pgcopy.pure lib/lockbox.pure lib/search.pure lib/folddata.pure lib/json.pure lib/sort.pure lib/uuid.pure lib/jwt.pure framework/http.pure lib/blob.pure framework/multipart.pure framework/html.pure framework/session.pure framework/assets.pure framework/oidc.pure framework/route.pure framework/multipart.pure framework/params.pure lib/text.pure lib/utf8.pure lib/normdata.pure lib/norm.pure lib/casedata.pure lib/case.pure lib/ucatdata.pure lib/rx.pure apps/crux/apierrors.pure apps/crux/schema.pure apps/crux/shapes.pure apps/crux/crux.pure apps/crux/social.pure apps/crux/notices.pure apps/crux/lists.pure apps/crux/leaders.pure apps/crux/setting.pure apps/crux/walls.pure apps/crux/staff.pure apps/crux/account.pure apps/crux/teams.pure apps/crux/messages.pure apps/crux/chat.pure apps/crux/medical.pure apps/crux/assign.pure apps/crux/asgw.pure apps/crux/asgt.pure apps/crux/asgx.pure apps/crux/asgs.pure apps/crux/asgk.pure apps/crux/asgv.pure apps/crux/reports.pure apps/crux/scans.pure apps/crux/roster.pure apps/crux/comps.pure apps/crux/compsc.pure apps/crux/compsa.pure apps/crux/compsu.pure apps/crux/compsk.pure apps/crux/compse.pure apps/crux/dues.pure apps/crux/duesw.pure apps/crux/duesc.pure apps/crux/duesf.pure apps/crux/duesf2.pure apps/crux/events.pure apps/crux/eventw.pure apps/crux/eventsl.pure apps/crux/feed.pure apps/crux/athlete.pure apps/crux/teamset.pure apps/crux/duesk.pure apps/crux/exportl.pure apps/crux/mcomp.pure apps/crux/announce.pure apps/crux/invite.pure apps/crux/resource.pure apps/crux/teamadm.pure apps/crux/teamclimb.pure apps/crux/publicapi.pure apps/crux/demo.pure"
build/pure test $L apps/crux/test.pure
build/pure serve $L main --frame http.framer --trap http.trap --db DIR --tick work --config apps/crux/crux.conf \
  --files public=../crux-app/public --key session=KEYFILE --key team_calendar_feed=FEEDKEY --key team_dues_checkout=CHECKOUTKEY --key team_dues_export=DUESEXPORTKEY --key team_training_export=TRAININGEXPORTKEY --key team_roster_export=ROSTEREXPORTKEY \
  --endpoint oidc.google=https://www.googleapis.com --endpoint oidc.apple=https://appleid.apple.com
```

`FEEDKEY` signs and checks the private calendar feed links (`feed.pure`) as Crux's Rails does: `python3 tools/railskey.py SECRET_KEY_BASE_FILE team_calendar_feed > FEEDKEY`, so links Rails handed out keep working. `CHECKOUTKEY` is the same for the salt `team_dues_checkout` (dues checkout links, `duesk.pure`). Exports are the same again for `team_dues_export`, `team_training_export` and `team_roster_export` (`exportl.pure`).

### The real React app in development

1. Build Crux's packs outside this repository: copy `package.json`, `yarn.lock`, `babel.config.js`, `postcss.config.js`, `tsconfig.json`, `config/shakapacker.yml`, `config/rspack/` and `app/javascript`, `app/assets` to a scratch directory, `yarn install --frozen-lockfile --ignore-scripts --ignore-engines`, then `NODE_ENV=production RAILS_ENV=production CRUX_SKIP_PACK_COMPRESSION=1 npx rspack build -c config/rspack/rspack.config.js` (about 7 s). Copy Crux's `public/` plus the new `public/packs/` to one directory.
2. Fill a database with the fictional demo (`demo.pure`): `echo x > one.txt; build/pure load $L --db DIR --rows demo.load=one.txt --key fields=FKEY`.
3. Serve with `--config apps/crux/crux.conf --config apps/crux/dev.conf --key fields=FKEY` and the packs directory as `--files public=...`. `dev.conf` turns on `/dev/sign_in/:id` (sign in as that user without Google or Apple; 404 otherwise).
4. Open `/dev/sign_in/7`. Search for "gran", pick Granite Hall, open Climbs, a climb, Mark as sent: every API call on that path answers 200.

`public` is Crux's `public/` after `bin/shakapacker` (or `rspack build`): the shell reads `packs/manifest.json` for the `application` entry's scripts and styles. The data comes from Crux's Postgres with `schema.sh` (`docs/import.md`); an empty `--db` serves an empty Crux.

## How the port is written

- **Rows are Crux's rows.** `schema.pure` is generated from Crux's schema, so `pure load` moves the production data unchanged and column names in handlers are Crux's (`(. climbs sends_count c)`). `T.blank` is a new row as Postgres would make it (column defaults, NULL as `pg.none`), and `(with users (users.blank) (name n) ...)` fills the columns a handler knows.
- **Responses are Crux's shapes.** `(with S.SerializedClimb (S.SerializedClimb.default) (id ...) ...)` then `S.SerializedClimb.json`: every field the front end's type names is present with its JSON type, whatever the handler sets; a field the port does not compute yet keeps its null or false default. `S.T.fields` extends an object (`ClimbOutline` adds `unsetting_soon`).
- **Routes are Crux's paths,** written as `(route.get q "/api/climbs/:id")` in the order of `config/routes.rb`; `ROUTES.md` is computed from those lines.
- **One request is a `cx`:** the database, the request, the viewer (`users.id`, `-1` the guest, as Crux's `User::GUEST_ID`) and the settings. Functions take at most six parameters, so handlers take `(x cx)`.
- **Auth is Crux's:** a signed session cookie holding the user id (`framework/session.pure`); API writes refused when cross-site (`Origin` not the app's, or `Sec-Fetch-Site: cross-site`, as `Api::ApiController#refuse_cross_site_requests`) and answered 401 for guests (`ensure_user_is_authenticated`). Sign-in is Google and Apple through `framework/oidc.pure`, at Devise's callback paths, finding the account by `provider` and `uid` as `User.from_omniauth`.

## What works

A climber can open `/app`, sign in with Google or Apple, search for a gym (accent-insensitive, `lib/search.pure`), pick it, see its walls and its climbs list (newest first, paged with Crux's cursor), open a climb, log a send (with the date, the attempts, the session, repeats and the gym's send count) and undo it, and follow or unfollow the gym. The climb page's comments (pins, attachments by Cloudflare id), replies and fist bumps work, and the gym's activity feed shows sends, comments and send milestones as Crux makes them (`social.pure`). Notifications are real (`notices.pure`): fist bumps, mentions, attachment tags, comments on a custom climb and replies to a post make them; the list pages, marks read or dismissed, and the tab's unread dot comes from the boot props. Their text is English only. Climb lists work (`lists.pure`): "My projects" and "My likes" from sign-up, liking a climb, private and public lists, adding and removing climbs, pins, the list's climbs through the climbs list's `list` filter, and the badges gym-owned lists give. The community leaderboards (`leaders.pure`) count sends, likes and climbers who sent a setter's climbs over 7, 30 or 365 days, in memory from the gym's climbs. Setting climbs works (`setting.pure`): post, edit, unset, mark active, publish, save as draft and delete, with Crux's validations and the new-climb feed item; in development, image uploads are kept as blobs and served at `/dev/images/ID/public` (Cloudflare Images in production is not wired yet). Not ported there: adjustable-wall angle grades, hold scans, the climb renderer (a drawn climb shows its photo), spray-wall limits and free-tier allowances. Gym managers add, edit (name, photo, adjustable angles) and remove walls (`walls.pure`); at a free gym any signed-in climber may, up to 2; wall history (retire, restore, undo) is not ported. Gym admins list, add, remove and change the roles of staff, and edit the gym's details (`staff.pure`); plans are not ported, so every role is assignable. A climber's settings work (`account.pure`): privacy, display and other settings, their own climb appearance (checked as Crux checks it), name and avatar, Patreon perks and the Supporters page name, notification settings, blocking users (their comments, replies, feed items and notifications are hidden from the blocker), the public API key (stored as a SHA-256 digest) and scheduling or cancelling account deletion; the job that deletes an account after its 14 days is not ported. The React app boots with the props `app#show` gives it (`authedUser`, `gym`, `climbTags`, `configurations`, `sessionUserId`, ...).

Not yet, among the screens above: other sorts and filters of the climbs list, gym plans and entitlements, the climber count, foot rules, beta videos, LED walls and angle grades, the climb renderer's signed image URLs, and the side effects of a send other than the feed (webhooks, push). `ROUTES.md` has the rest.

## Gaps found

Recorded in `docs/crux-gaps.md` ("Porting").
