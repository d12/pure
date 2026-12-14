# Crux screens in Pure, compiled to WebAssembly

Stage 5 of the Pure front end (`docs/frontend-wasm.md`): Crux's screens rewritten as Pure front ends, served beside the React app by the port of Crux (`apps/crux`), one screen at a time. This folder belongs to the front-end work. `apps/crux/*.pure` (the server, the API, the generated tables and shapes) belong to the port and are only read from here.

| File | What |
|---|---|
| `climbs.pure` | The gym's climbs list (`cl.*`): photo tiles as in `components/ClimbGallery/ClimbGalleryTile.tsx` (grade in the gym's colours, sent tick, name, setter or wall, sends, rating), the sent/not-sent switch, wall and sort pickers, search by name or setter, the filters kept in the address. It reads Crux's own API JSON. Browser entry: `cl.main`. |
| `climb.pure` | The climb page (`cp.*`): photo, grade, wall, setter, set date, description, sends and rating; your sends with Mark as sent (Crux's dialog: when, how many attempts; checked by the app, with Crux's messages), Log repeat and Undo last send; everyone's sends; the comments and Crux's comment box (signed in only; an empty comment is refused, a failed post keeps the words). Reads `/api/climbs/:id`, `/sends`, `/api/climb_comments/:id`; writes `POST /api/send_climb/:id`, `/api/destroy_send/:id`, `/api/climbs/:id/comments`. Browser entry: `cp.main`. |
| `gyms.pure` | Gym search (`gs.*`): type a name, wait for a 250 ms pause, ask `GET /api/search_gym_by_name`, and show a reply only if no later request is out (a slow early reply never overwrites a later one); each gym opens its climbs. The reply's JSON is kept raw and read by the view, so `update` has no parser. The query is kept in the address. Browser entry: `gs.main`. |
| `gym.pure` | The gym page (`gp.*`): banner, icon, name, location, description, climber and send counts, Follow (shown at once, put back with a message if Crux refuses), the way to the climbs and to gym search, and the recent activity (sends, comments, milestones, new climbs, messages) read from `GET /api/gyms/:slug/activity_feed`. Browser entry: `gp.main`. |
| `serve.pure` | `cw.main`: apps/crux's `handle`, plus `GET /w/gyms`, `/w/gyms/:gym`, `/w/gyms/:gym/climbs` and `/w/gyms/:gym/climbs/:id` rendered on the server by the screen's first step (flags from Crux's API, called in-process for the same viewer, kept to the fields the screen reads by `cl.lean`) and the screens' files under `/w/`. |
| `crux.css` | Crux's light theme and gallery tiles, as plain CSS. |
| `test.pure` | The page on the demo world: rendered list, drafts, 404, the server's markup equal to the module's first view. |

## Running it

```
L="... apps/crux's files, as apps/crux/README.md ..."
W="lib/list.pure lib/tzdata.pure lib/tz.pure framework/i18n.pure framework/ui.pure apps/crux/wasm/strings.pure apps/crux/wasm/climbs.pure apps/crux/wasm/climb.pure apps/crux/wasm/gyms.pure apps/crux/wasm/gym.pure apps/crux/wasm/serve.pure"
C="lib/bytes.pure lib/json.pure lib/sort.pure lib/list.pure lib/time.pure lib/tzdata.pure lib/tz.pure framework/http.pure framework/html.pure framework/i18n.pure framework/ui.pure apps/crux/wasm/strings.pure apps/crux/wasm/climbs.pure"
mkdir -p files/w && for lg in en fr pt it nl es fi cs vi de; do c=$(echo "$C" | sed "s|strings.pure|strings.$lg.pure|")
  build/pure wasm $c -o files/w/climbs.$lg.wasm --step cl.main
  build/pure wasm $c apps/crux/wasm/climb.pure -o files/w/climb.$lg.wasm --step cp.main
  build/pure wasm $c apps/crux/wasm/gyms.pure -o files/w/gyms.$lg.wasm --step gs.main
  build/pure wasm $c apps/crux/wasm/gym.pure -o files/w/gym.$lg.wasm --step gp.main; done
cp framework/ui.js src/wasm-host.js apps/crux/wasm/crux.css files/w/
build/pure test $L $W apps/crux/wasm/test.pure
build/pure serve $L $W cw.main --frame http.framer --trap http.trap --db DIR --config apps/crux/crux.conf --config apps/crux/dev.conf \
  --key session=KEYFILE --key fields=FKEY --files public=../crux-app/public --files w=files
```

Then sign in at `/dev/sign_in/7` and open `/w/gyms`. `node tests/crux-wasm.cjs` does all of this on the demo database and checks the screen in Chromium.

## Where it stands

Words: Crux's own, in its 10 languages (`strings.py` writes `strings.pure` and the one-language `strings.LANG.pure` from `../crux-app/app/javascript/locales/app/*.json`; rerun it when Crux's strings change, never edit the output). A screen's model carries `lang` from the flags; `update` sets message codes, the view says them.

Not yet, against the React list: the official/custom switch (this screen lists custom climbs, the demo's kind), angles, tags, circuits, beta-video and date filters, multi-select and staff tools, the fast-find drawer, localized dates (ISO dates still), offline mode, long-press, infinite paging past 500. On the climb page: angles, ratings and suggested grades in the dialog, beta videos, photos and videos in comments, replies and fist bumps, lists, the climb's history, staff tools.

## Writing a screen

`decode` parses (the form, the API's JSON) and `update` decides on parsed values. Claims over every event then need no parser: with the JSON read inside `update`, the climb page's two claims came back `unknown` (spurious counterexamples through the parsers' summaries), and with it in `decode` they are proved in milliseconds. A reply that only replaces data (the reloaded sends) can skip `update` altogether.
