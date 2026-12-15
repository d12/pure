# Pure for agents: a JSON server with storage

Read `docs/language.md` first (syntax, semantics, the general library card); this page adds what a server needs: tables, the server entry, and the server card. Copy `framework/examples/api.pure` and check with `framework/examples/check.py`.

## 1. Tables (`lib/table.pure`, `docs/tables.md`)

```
(table lang.note "N" (id int) (owner int) (text bytes) (key id) (index by-owner owner) (check text-length (len text 1 140)))
(def lang.add-note ((d db) owner (text bytes)) db
  (case lang.note.saved (lang.note.save d (new lang.note (lang.note.next-id d) owner text)) (ok (d2) d2) (taken (x) d) (invalid (w) d)))
```

A table generates its record `T` and these functions:

| Generated | Meaning |
|---|---|
| `(T.get d id)`, `(T.has d id)` | read a row (the zero row if absent), presence |
| `(T.save d r)` | insert or replace a row; returns sum `T.saved`: `ok d2`, `taken index`, and `invalid rule` (only if the table has checks). A save must be `case`d |
| `(T.del d id)` | delete a row and its index entries |
| `T.count`, `T.nth`, `T.before`/`T.after d id limit` | counts and pages (newest first / oldest first); `nth`, `before`, `after` return rows, not ids |
| `T.next-id` | 1 + the highest id ever saved |
| `T.IX.count/.nth/.before/.after` | non-unique index `IX` |
| `T.IX`, `T.has-IX` | unique index `IX` |
| `T.valid` | the table's invariant over the whole database |
| claims `T.save-has`, `T.save-checks`, `T.del-removes`, ... | proved automatically |

Fields are `int`, `bytes`, `option<int>` or `option<bytes>`; arrays and records are not stored, so a list (tags) is one `bytes` field you encode (joined with a byte that cannot occur) or another table. Changing a table's fields, key or indexes changes its stored layout and needs a `(migration ...)`. Adding a check does not.

**Changing a table that already holds data** (a new field, key or index). `pure serve` refuses a database stamped with another layout and never migrates, so keep the old layout under a new name, map each row, and run `pure migrate` before `pure serve` in the run script:

```
(table room-v1 "r" (id int) (name bytes) (key id))                   ; the old form, renamed; same tag "r"
(table room "r" (id int) (name bytes) (buffer int) (key id))         ; the new one
(def room-1-2 ((o room-v1)) room (new room (. room-v1 id o) (. room-v1 name o) 0))
(migration rooms-add-buffer (from room-v1) (to room) (via room-1-2))
; run: pure migrate APP.pure --db "$DATA_DIR" && exec pure serve APP.pure main ... --db "$DATA_DIR"
```

A fresh or already-migrated database is a no-op for `pure migrate`. A second change adds `room-v2` and a migration from `room-v1` to `room-v2` and one from `room-v2` to `room`: chains run in declaration order. To test it, keep a data directory written by the old program and start the new one on it. Details: `docs/tables.md`, Migrations.

## 2. The server

Copy `framework/examples/api.pure` (a notes API: tables, routing on method and path segments, JSON in and out, ETag/If-Match, JSON error bodies, an admin token, tests on literal requests). Its header has the run line:

```
pure serve APP.pure main --frame frame --trap http.trap --db DIR --config-env --port PORT
```

- **Entry.** `(def main ((d db) (x http.in) (c cfg)) http.dbout ...)`: `http.parse x` gives `http.request` (method, path, query, headers, body); `(http.header r "if-match")` reads a header (case-insensitive, trimmed); `http.render` writes the response.
- **One request is one transaction.** The host commits and fsyncs before the reply, so a 2xx survives SIGKILL. Requests run one at a time per worker (`--workers 1`, the default), so concurrent requests already behave as if serial. Tables: section 1.
- **Settings from the environment.** A last parameter `(c cfg)` is a record of `bytes`/`int` fields; `--config-env` fills each field from the environment variable of its name upper-cased with `-` as `_` (`admin-token` from `ADMIN_TOKEN`, exact bytes), and `--config FILE` from `name = value` lines (`docs/jobs.md`).
- **Framer errors.** `http.framer` answers a malformed request or an oversized head itself, as text; wrap it as `frame` does to answer in JSON.
- **Clock.** `(. http.request now r)` is wall-clock ms. There is no `env` per request; a header the spec defines (a test clock) is read with `http.header`.
- **Files.** The database lives in `--db DIR`; compiled code is cached in `.pure-cache` in the working directory (`PURE_CACHE=DIR` moves it). The server listens on every interface at `--port`.
- **Query strings.** `(http.query r "limit")` is the decoded value, `""` both when absent and when empty; `(http.query-has r "limit")` tells them apart.
- **Limits.** A request has no step limit on loops; it is bounded by the arena (memory) only. `--max-steps` applies to effect flows.
- **Trimming.** `bytes.trim` drops ASCII space, `\t`, `\n`, `\v`, `\f`, `\r`; a spec that names a narrower set needs its own trim.
- **JSON in.** `(json.valid b)`, `(json.kind b at)` (4 string, 6 object, ...), `(json.field b 0 "name")` (position or -1), `json.str-at`, `json.int-at`, `json.entries` (every member, to reject unknown ones), `json.canonical`. **JSON out:** `json.quote` for strings, `bytes.format-int` for numbers, or the `json.obj`/`json.f` builders.

**Checking the running server.** Copy `framework/examples/check.py` next to your program and set `SERVER = ["./run"]`: it starts your server on a free port with a fresh `DATA_DIR`, shows the server's output if it fails to start, stops only the process it started (never `pkill`: other servers on the machine are not yours), and `restart(kill=True)` tests durability. Write one `check(...)` per spec example and rule (`req` returns status, headers, parsed JSON; a dict in `want` matches any object holding those members) and rerun `python3 check.py` after each fix: it prints only failures.

The server card: the calls a JSON API needs beyond the library card in `docs/language.md`, with parameters, result and edge cases, so you need not map `framework/http.pure` or `lib/json.pure`. Tables: section 1 (`T.next-id` is 1 + the highest id ever saved, so ids are never reused). The template loads `lib/sys.pure`, `lib/sort.pure`, `lib/text.pure`, `lib/utf8.pure` and `lib/time.pure` too, so every card name works in a copy. For a name not here, `build/pure map FILE NAME`.

```
; request (framework/http.pure); r = (http.parse x)
(. http.request method r) path query headers body now   ; path without the query; now = wall-clock ms
http.header (r "if-match") -> bytes       ; case-insensitive name, value trimmed, "" if absent
http.query (r "limit") -> bytes           ; first occurrence, %XY and + decoded; "" when absent or empty
http.query-has (r "limit") -> int         ; present, even with an empty value
; repeated parameters (tag=a&tag=b): walk (sys.split (. http.request query r) 38), split each at "=", http.pct-decode the value
http.body-size (r) -> int                 ; declared body length
; body limits: answer your own limit (413) in the handler on http.body-size, as the template does, never in frame
;   (closing before the body is read resets the client); a body over 1 MiB is spooled (body "", in blob), over 16 MiB the framer answers 413
bytes.split-nth (s 47 k) -> bytes         ; path segment k by "/" ("/notes/12": k 1 = "notes", 2 = "12")
; response
(new http.response status headers body "")   ; headers: "name: value\r\n" lines, e.g. "etag: \"3\"\r\nlocation: /notes/1\r\n"
http.json (status body) -> http.response  ; with content-type: application/json
http.with-header (resp name value) -> http.response   ; an empty value is left out
http.render (resp 0) -> bytes             ; the wire bytes: put in (new http.dbout d (http.render ...) "")
; JSON in (lib/json.pure): positions into the body bytes b; the document starts at 0
json.valid (b) -> int                     ; strict RFC 8259, UTF-8 checked
json.kind (b at) -> int                   ; 0 nothing, 1 null, 2 bool, 3 number, 4 string, 5 array, 6 object
json.field (b at "name") -> int           ; position of member name of the object at at, or -1
json.entries (b at) -> (arr int)          ; [key0 value0 key1 value1 ...] positions; json.str-at a key for its name
json.elements (b at) -> (arr int)         ; position of each array element; json.length (b at)
json.str-at (b at) -> bytes               ; decoded string, "" if not a string
json.int-at (b at dflt) -> int            ; an integer with no fraction/exponent that fits 64 bits, else dflt
json.bool-at (b at dflt) -> int           ; 1 true, 0 false, else dflt
json.num-at (b at) -> bytes               ; a number as written ("12.50"), "" if none
json.get-str (b "name") json.get-int (b "name" dflt)   ; members of the top-level object
json.canonical (b) -> bytes               ; one byte form per value (compare two bodies for equality)
; JSON out
json.quote (s) -> bytes                   ; "s" with escapes; build objects with bytes.cat3/join, or:
json.bytes (json.obj (json.f+ (json.f "id" (json.int 1)) (json.f "tags" (json.strs tags))))
json.null () json.bool (b) json.int (n) json.str (s) json.strs (arr) json.ints (arr) json.list (arr of json)
; dates (lib/time.pure); t = ms since the epoch, z = day number
time.valid-date (y m d) -> int; time.days-from-civil (y m d) -> z; time.civil (z) -> time.date (y m d); time.weekday (z): 0 = Sunday
time.at (y mo d h mi s) -> t; time.parts-of (t) -> time.parts; time.iso (t) -> "YYYY-MM-DDTHH:MM:SS.mmmZ"; time.iso-date (z) -> "YYYY-MM-DD"
time.day () = 86400000 (ms); time.pad (n w) -> zero-padded digits
```

