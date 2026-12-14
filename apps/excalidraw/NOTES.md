# Pure Draw for agents: how the editor is wired and how to change it

Pure Draw has five files, each with its own name prefix:

| File | Prefix | What it is |
|---|---|---|
| `app.pure` | `xa.` | the editor, compiled to Wasm |
| `scene.pure` | `xs.` | elements, the proved merge rule, SVG rendering |
| `server.pure` | `xv.` | the page, files and rooms |
| `static.pure` | `xp.` | the GitHub Pages build |
| `test.pure` | `xt.` | the editor driven by messages; it loads everything |

- **Finding things.** Run `build/pure map apps/excalidraw/test.pure NAME`. Name `test.pure` so the tests are loaded and the reach lists are filled.
- **Suite.** `make app-draw` runs the tests, plus the server claims through `tests/prove-check.sh`.
- **Where the claims are.** All of them are in `server.pure` (`xv-never-5xx`, `wrong-xv-always-200`, `xv-*` summaries) and `scene.pure` (`xs.pick` merge claims). Editor changes reach the server claims only through `xv.handle` rendering `xa.view`.

## The step loop
- **The step.** The page calls `xa.main ((x xa.in)) xa.out` for every message. `xa.go m msg now` dispatches on the message kind and returns `xa.step` (the new model `m`, plus effects `fx`).
- **Message kinds.** Each message is a tab-separated line, `KIND\tARG\tVALUE`:

  | Kind | What it carries | Handled by |
  |---|---|---|
  | `xd.k` | key name in VALUE | `xa.key` |
  | `xd.act` | action name in ARG; menu and context-menu clicks | `xa.act` |
  | `xd.p` | pointer events | `xa.pointer`, which calls `xa.down`/`move`/`up`/`dbl`/`wheel` |
  | `xd.tool` | tool change | |
  | `xd.set`, `xd.color` | style changes | `xa.style` |
  | `xd.live` | room socket events | |
  | `xd.flush` | timer: send queued changes | |
  | `xd.app` | stored settings arriving | |
  | `xd.loaded` | stored scene arriving | |

  Kinds that `xa.go` does not handle fall through to `xa.go2`.
- **The model.** `xa.model` is one big record. It is built in exactly one place, `(new xa.model ...)` in `xa.init`, and that `new` is positional. Add new fields at the END of the record and append the value at the end of that `new`. Change fields everywhere else with `(with xa.model m (field v))`.
- **Effects.** `xa.stay m` returns a step with no effects. `xa.with1 m fx` returns one effect. `xa.saved m` persists after a change:
  - in a room, it queues a flush (`xa.flush-later`);
  - alone, it stores `xd.scene` in localStorage.

## Actions, keys, menus (most features touch several of these strings)
- **Actions.** An action is a word handled in `xa.act`, which falls through to `xa.act2` and then `xa.act3`: an `if` chain of `(bytes.eq a "word")` branches.
  - Add a new branch to `xa.act3`, the shortest chain.
  - Every `if` you add needs one more `)` at the end of that chain. Check with `build/pure fmt --parens apps/excalidraw/app.pure`.
- **A keyboard shortcut must be listed in THREE strings,** plus the help:
  1. `xa.canvas-keys`: the page's allow-list. The shim only sends listed keys, and it prevents the browser's default for them.
  2. `xa.key-acts`: the map from key to action, as `KEY action|KEY action|...`.
  3. `xa.view-acts`: only if the action must also work in view mode. Keys are refused in view mode unless their action is listed here.
  4. `xa.shortcuts`: the help dialog, as `Label|Keys,Label|Keys,...`.
- **Key names** are built by the shim (`framework/ui-x.js`, `mods`):
  - modifiers are written `ctrl+` (Cmd counts as Ctrl) and `alt+`;
  - `shift+` is added only for named keys (`shift+ArrowLeft`);
  - a shifted letter arrives as its capital, so Ctrl+Shift+D is `ctrl+D`;
  - tools are single letters (`xa.tool-keys`).
- **Menus.**
  - **Main menu:** `xa.menu` builds `(arr N i ...)` items by index with `xa.item "action" "Label — Keys" "svg path" on`. Inserting an item means raising N and renumbering the items after it.
  - **Context menu:** `xa.ctx-acts` returns a `Label|action,...` string, one list for an empty selection and one for a selection. `xa.ctx-menu` renders it and sizes itself from the item count.
- **View mode is enforced ONLY on keys** (`xa.key`). These all still reach their handlers in view mode, so an action that must not run there checks `(. xa.model viewm m)` itself:
  - a right-click opens the context menu (`xa.down` handles button 2 before the view-mode check);
  - `xd.act` clicks go straight to `xa.act`;
  - `xd.set` styles go straight to `xa.style`.

## Editing the scene
- **Elements** are `xs.el` records (`scene.pure`). Their fields include `id`, `kind`, `x`/`y`/`w`/`h`, `ang`, `del` (a tombstone), `lock`, `grp`, `cont` (a text's container), `frame`, `ver`/`nonce` (for the merge), style, and `pts`.
- **Helpers.**
  - Reading: `xa.live m` (elements not deleted, in z order), `xa.selected m`, `xa.get m id`, `xa.ids es`.
  - Building: `xa.new-el`, `xa.shift`, `xs.box`/`xs.rbox` (a box with rotation), `xs.scene-box es`.
- **A change has three parts:**
  1. `(xa.edit m e2)`: stores a new version of the element and, in a room, queues its id in `out` (`xa.dirty`). That queue is the only thing that syncs to the room.
  2. `(xa.remember m before)`: ONE undo entry holding the elements as they were. Call it once per user action. Its `before` lists the changed elements' old versions, and new elements as `(with xs.el e (del 1))`.
  3. `xa.saved`: persists the change.

  Example: `xa.paste` (copies with new ids) or `xa.each-sel`.
- **Groups.** Selecting one element selects its whole group (`xa.expand`). `xa.with-deps` adds what moves with a selection: bound texts, bound arrows, frame contents.

## Settings and rendering
- **Page settings** (canvas colour, grid, dark) are one line stored under `xd.app`:
  - `xa.app-line` writes it as `(arr N i ...)`, with values at even indices and `"\t"` at odd ones;
  - `xa.app-loaded` reads it back with `bytes.split-nth t 9 K`;
  - a missing field reads as `""`, which parses to 0, so lines saved by older versions keep working;
  - toggles go through `xa.app-saved` so that they persist.
- **The canvas.** `xa.canvas` is an `<svg>` with one zoom/pan `<g>`. Inside it, in order: the grid (`xa.grid-html`), the cached element renderings (`xa.scene`), `xa.overlay` (selection and handles), cursors and the laser. A new layer goes into that `html.cat` chain.
  - Sizes that must stay constant on screen are divided by the zoom: `(xs.n (/ (* PX 10000) (. xa.model zoom m)))`, where `xs.n` takes hundredths.
  - Dark mode inverts the whole canvas through CSS (`static/xd.css`).
- **The page** is `xa.view`. Its other parts are `xa.toolbar`, `xa.props` (the style panel), `xa.topright`, `xa.bottom`, `xa.panel` and `xa.panel2` (dialogs: help, export, share, find, library) and `xa.ctx-menu`.

## Tests (`test.pure`)
- **Running messages.**
  - `(xt.run "MSG\nMSG")` runs messages from `xa.init` and returns the model. `(xt.from m "MSG")` continues from `m`.
  - `(xt.fx m "MSG")` returns the last step's effects as text. Use it to check a store or a socket send.
- **Messages.**
  - Keys: `"xd.k\t\tctrl+z"`.
  - Actions: `"xd.act\tdelete"`.
  - Shapes: `(xt.rect x0 y0 x1 y1)` draws a rectangle, and `(xt.two)` is a model with two rectangles.
- **Reading the model.** `(xt.n m)` counts live elements, and `(xt.e m k)` is the k-th.
- **Room tests.** Start from `(xa.init "\thttps://draw.example" 0)`, then send `xd.act\tshare`. Check `(. xa.model out m)`, the ids queued for sending.
- **Reach.** Nearly every test reaches `xa.init`, so `pure map` reach lists are long. Name tests with `PURE_TEST_ONLY=xt-NAME`, and run `make app-draw` last.
- **Browser checks** are in `tests/excalidraw-editor.cjs`, `excalidraw-browser.cjs` and `excalidraw-static.cjs`. `tools/verify.py` selects them by change.
