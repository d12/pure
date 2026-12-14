# Pure Draw: a port of Excalidraw to Pure

A collaborative whiteboard with a hand-drawn look, written entirely in Pure: the editor is Pure compiled to
WebAssembly, the server is `pure serve` with the Pure database, and live rooms go over the framework's WebSockets.
It is a port of [Excalidraw](https://github.com/excalidraw/excalidraw) (MIT); see `NOTICE` for the licences of the
works it reimplements. It is not affiliated with the Excalidraw project and uses none of its branding.

Front end only (no server, the drawing kept in the browser, no rooms): `sh apps/excalidraw/build.sh --static DIR` writes a folder any static host serves (`static.pure`; live at https://d12.github.io/pure/draw/, checked by `node tests/excalidraw-static.cjs [URL]`).

Deploying it on AWS: `make draw-aws` provisions and deploys everything in one command (`DEPLOY.md`).

## What it does

- Tools: selection, rectangle, diamond, ellipse, arrow, line, free draw, text, eraser, hand (keys `v r d o a l p t e h`
  or `1`-`9`, `0`), with tool lock.
- Hand-drawn rendering in the style of Rough.js: double-stroked wobbly lines from each element's seed, hachure,
  cross-hatch and solid fills, roughness, stroke width, opacity, stroke and background colours, Virgil text in
  four sizes. Free draw is smoothed (Catmull-Rom); arrows get heads.
- Editing: click/shift-click/box selection, move, resize by 8 handles, double-click to edit text, duplicate,
  delete, bring to front/back, copy/cut/paste within the page, select all, undo/redo, arrow-key nudging,
  pan (hand tool, wheel, middle button) and zoom at the pointer (ctrl+wheel, `+`/`-`, fit `!`).
- Files: open and save `.excalidraw` JSON (the scene's elements in Excalidraw's own format), export PNG (1x-3x,
  with or without background) and SVG. The scene is kept in `localStorage` between visits.
- Live rooms: Share makes a room at `/r/ID` (12 random characters); everyone at that link draws together, sees each
  other's pointers, and the room is stored in the database so it outlives every browser. Copy link puts the room's
  address on the clipboard. Edits made while the socket is down are sent when it reconnects.
- Accessible controls (labelled buttons, dialogs as `<dialog>`, keyboard throughout), server-rendered first paint.

## Layout

| File | Prefix | What |
|---|---|---|
| `scene.pure` | `xs.` | Elements, the merge rule, the line format, hit tests, and rendering to SVG (rough lines, fills, text). Shared by the page and the server. |
| `app.pure` | `xa.` | The editor: one model, pointer/key/message handling, undo, the room client, `.excalidraw` import/export, the view. The step entry `xa.main` is what `pure wasm --step` compiles. |
| `server.pure` | `xv.` | The page (server-rendered by the app's own first step), static files, and the room service over `framework/live.pure`: `xv.main`, `xv.push`. |
| `static/` | | `xd.css`, the Virgil font and its licence, the favicon. |
| `build.sh` | | Builds the browser files into a directory; `--files` prints the server's load list. |
| `deploy/` | | `aws.pure` (the one-command AWS deploy, `make draw-aws`), `install.sh` (one EC2 instance from nothing), `release.sh`, `update.sh`, `pure-serve`, `Caddyfile`. |

The framework gained only generic pieces for this (`framework/ui.js`, `ui.pure`, `view.pure`): pointer surfaces
(`view.pointer`: `data-pointer`, coalesced per frame, with sizes), page-wide shortcuts (`view.hotkeys`:
`data-global`), and the effects `download`, `png` (SVG rasterised in the browser), `copy` (clipboard) and `read`
(a picked file's text).

## Rooms and the database

Every element is one line (`xs.encode`): id, kind, geometry, style, seed, version, nonce, deleted flag, z order,
text and points. A room keeps, per element, its newest version under `xd/ROOM/e/ID` and an index by commit sequence
under `xd/ROOM/s/SEQ`, so a client that reconnects asks for everything after the last sequence it saw (`xv.since`)
and nothing is sent twice. A `put` keeps an element only if it is newer by the merge rule; then the room's topic is
notified and `xv.push` sends each subscriber what changed after its cursor. Pointers are not stored.

## What is proved

- **Rooms converge.** `xs.pick` (higher version wins, equal versions go to the lower nonce, then the line) is
  commutative, associative and idempotent (`xs-pick-commutes`, `-associates`, `-idempotent`) and never picks the
  older of two (`xs-pick-never-goes-back`), so every client and the server reach the same scene whatever order
  edits arrive in. `wrong-xs-last-writer-wins` (arrival order decides) is refuted.
- **The server cannot answer 5xx.** `xv-never-5xx`: for every request, the status is below 500
  (`wrong-xv-always-200` is refuted: bad rooms and missing files are 404s).

`PURE_PROVE_ONLY=NAME build/pure prove $(sh apps/excalidraw/build.sh --files)` proves one; each takes milliseconds.

## Build, run, test

```sh
make
sh apps/excalidraw/build.sh build/draw
build/pure serve $(sh apps/excalidraw/build.sh --files) xv.main --frame live.framer --trap live.trap \
  --push xv.push --db /tmp/draw-db --files ui=build/draw --port 8080
# open http://localhost:8080 ; Share makes a room
build/pure test $(sh apps/excalidraw/build.sh --files)          # 232 tests
node tests/excalidraw-browser.cjs                                  # the real server in Chromium (23 checks)
```

`pure wasm-check` of the app's files agrees with the native results on every test. ARM64: all tests pass on
`build/pure-a64` under qemu, also with `PURE_TEST_PROD=1`.

## Sizes

The editor module is 87.5 KB (35.1 KB gzipped, served as `draw.wasm.gz`), plus the shim (`ui.js` 2.9 KB and
`ui-x.js` 2.1 KB gzipped; `ui-net.js`, 0.7 KB, for rooms) and the Virgil font (61 KB).

## Not ported

Images, frames, libraries, laser pointer, collaboration end-to-end encryption (rooms are private by their
unguessable link; the server can read them), element binding of arrows to shapes, grid and snapping, dark mode,
mobile toolbar layout, localisation.
