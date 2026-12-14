# Crux screens in Pure, compiled to WebAssembly

Stage 5 of the Pure front end (`docs/frontend-wasm.md`): Crux's screens rewritten as Pure front ends, served beside the React app by the port of Crux (`apps/crux`), one screen at a time. This folder belongs to the front-end work. `apps/crux/*.pure` (the server, the API, the generated tables and shapes) belong to the port and are only read from here.

| File | What |
|---|---|
| `climbs.pure` | The gym's climbs list (`cl.*`): photo tiles as in `components/ClimbGallery/ClimbGalleryTile.tsx` (grade in the gym's colours, sent tick, name, setter or wall, sends, rating), the sent/not-sent switch, wall and sort pickers, search by name or setter, the filters kept in the address. It reads Crux's own API JSON. Browser entry: `cl.main`. |
| `serve.pure` | `cw.main`: apps/crux's `handle`, plus `GET /w/gyms/:gym/climbs` rendered on the server by the screen's first step (flags from Crux's API, called in-process for the same viewer, kept to the fields the screen reads by `cl.lean`) and the screens' files under `/w/`. |
| `crux.css` | Crux's light theme and gallery tiles, as plain CSS. |
| `test.pure` | The page on the demo world: rendered list, drafts, 404, the server's markup equal to the module's first view. |

## Running it

```
L="... apps/crux's files, as apps/crux/README.md ..."
W="lib/list.pure framework/ui.pure apps/crux/wasm/climbs.pure apps/crux/wasm/serve.pure"
C="lib/bytes.pure lib/json.pure lib/sort.pure lib/list.pure framework/http.pure framework/html.pure framework/ui.pure apps/crux/wasm/climbs.pure"
mkdir -p files/w && build/pure wasm $C -o files/w/climbs.wasm --step cl.main
cp framework/ui.js src/wasm-host.js apps/crux/wasm/crux.css files/w/
build/pure test $L $W apps/crux/wasm/test.pure
build/pure serve $L $W cw.main --frame http.framer --trap http.trap --db DIR --config apps/crux/crux.conf --config apps/crux/dev.conf \
  --key session=KEYFILE --key fields=FKEY --files public=../crux-app/public --files w=files
```

Then sign in at `/dev/sign_in/7` and open `/w/gyms/granite-hall/climbs`. `node tests/crux-wasm.cjs` does all of this on the demo database and checks the screen in Chromium.

## Where it stands

Not yet, against the React list: the official/custom switch (this screen lists custom climbs, the demo's kind), angles, tags, circuits, beta-video and date filters, multi-select and staff tools, the fast-find drawer, translations (English only; `framework/i18n.pure` is the way), offline mode, long-press, infinite paging past 500. Tiles open the React climb page.
