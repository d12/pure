# Typed tables and migrations

Status: built. `(table ...)` and `(migration ...)` forms (`src/table.c`), their encodings in Pure (`lib/table.pure`), `pure migrate` and the layout check in `pure serve --db` (`src/migrate.c`), the example `examples/tables.pure`, and the feed app (`examples/app/feed.pure`) stored entirely in tables.

The database (`docs/db.md`) is an ordered map from bytes to bytes. Before tables, an app hand-wrote every key prefix, codec, index and mirror, and nothing stopped one `db-put` of an index being forgotten: the feed app had ten prefixes and two mirrors kept in step by hand. A table declares the structure once, and loading expands it into ordinary definitions that maintain it. This is a language/library layer, not part of the web framework (`docs/architecture.md`): nothing in it knows about HTTP.

## The form

```
(table T "P" (field int|bytes)... (key f...) (unique IX f...)... (index IX f...)...)
(migration M (from A) (to B) (via F))
```

- `T` names the table and its record: `(rec T (field T)...)` is generated, so rows are ordinary records.
- `"P"` is the key prefix (1 to 32 printable bytes). Two tables with the same prefix are two layouts of the same data: an old one and the one a migration leads to.
- `(key f...)`: one to five `int` fields. A single key is an id; several make a composite key (a join table such as `(follows (from int) (to int) (key from to))`).
- `(unique IX f...)` and `(index IX f...)`: up to 16 indexes of up to 4 fields each. A non-unique index is how has-many works: the posts of an author are the range of one `author` value.

Fields are `int` or `bytes`; nested records, sums and arrays are not stored (encode them as bytes, or use another table).

Loading the form is pure text expansion (`PURE_SHOW_TABLES=1` prints it): the generated definitions are type checked, compiled, traced, selected and proved exactly like hand-written ones, so tables add no new trusted machinery below the reader. Load `lib/table.pure` with any program that declares a table. Names are global, so a table cannot share a name with a function (the feed app's join table is `follows` because `follow` is a handler, and its sessions table is `token` because `framework/session.pure` owns the `session.` names).

## What a table generates

For `(table post "p" (id int) (author int) (at int) (body bytes) (key id) (index by-author author))`:

| Definition | Meaning |
|---|---|
| `post` (record), `post.saved` (sum: `(ok (d db))`, `(taken (index int))`) | the row; the result of a save |
| `(post.get d id)`, `(post.has d id)` | the row (the zero row if absent; its key fields are the given ones), presence |
| `(post.save d r)` | insert or replace by key, maintaining every index; `taken x` (index x, from 1) if a unique value is held by another row, and then nothing is written. `case` forces the caller to handle it |
| `(post.del d id)` | delete the row and its index entries; no-op if absent |
| `(post.count d)`, `(post.nth d i)` | rows; the i-th in key order (`db-rank`/`db-nth`, O(log n)) |
| `(post.before d id limit)`, `(post.after d id limit)` | `(arr post)`: up to `limit` rows with key below `id`, newest first, or above it, oldest first (single int key) |
| `(post.next-id d)` | 1 + the highest id ever saved: ids are never reused, even after a delete |
| `(post.by-author.count d a)`, `(post.by-author.nth d a i)`, `(post.by-author.before d a id limit)`, `.after` | has-many over a non-unique index |
| for `(unique by-name name)`: `(T.by-name d v)`, `(T.has-by-name d v)` | the row holding v (zero row, key fields `MIN`, if none) |
| composite key `(key from to)`: `(T.from.count d v)`, `(T.from.nth d v i)`, `(T.from.before d v to limit)`, `.after` | rows sharing the leading key field, without an index |
| `(post.enc r)`, `(post.dec id v)`, `(post.key id)`, `(post.at d k)` | codec and keys, if code needs them |
| `(post.valid d)` | the table's invariant over the whole database (below) |
| `post.layout`, `post.stamp`, `post.stamped`, `post.empty` | the layout hash and its stamp in the database (migrations) |

Pages are arrays built with `db-rank` and `db-nth`, so no element body contains a loop, and building a page is O(limit log n).

### Keys

All of a table's keys lie in `[P\0, P\3)`, so tables never overlap:

```
P \0 pk                -> row value      pk: each key field, 8 bytes big-endian with the sign bit flipped (sorts as signed)
P \1 x vals            -> pk             unique index number x (one byte, from 1); a bytes value last is raw
P \1 x vals pk         -> ""             non-unique index: the range of one vals is the has-many
P \2 "l"               -> layout hash    16 bytes (BLAKE3 of prefix, fields, key and indexes)
P \2 "s"               -> highest id saved
```

An index value of type `bytes` inside a key is an 8-byte length then the bytes, so no value's encoding is a prefix of another's and the range of one value is exact (bytes index values sort by length, then content). An index is named in keys by its position, not its name: keys of different indexes then differ at a fixed offset, which the solver sees at once (with names there, a two-unique-index claim timed out). Reordering indexes changes the layout, which is what migrations are for.

A row value holds the non-key fields: a header of 8 bytes per field (an `int`, or a `bytes` field's length), then the `bytes` contents in order. Decoding is slices at offsets computed from the header, with no loop.

## Guarantees

**Claims generated with every table**, proved for every database (no invariant assumed) and every length unless noted, by the own solver or Z3:

| Claim | Statement | Time (sandbox) |
|---|---|---|
| `T.save-has` | a save that answers `ok` stores the row | 1 ms |
| `T.save-finds-IX` | after an `ok` save, the unique lookup of r's values gives r's key | 5-12 ms |
| `T.del-removes` | after `del`, the row is absent | < 1 ms |
| `T.save-stays-inside`, `T.del-stays-inside` | no key outside the prefix changes (so tables are independent) | 2-3 s |
| `T.codec-F` | decoding the encoding gives field F back, every byte | 0.05-0.6 s |

Two kinds are claimed `bounded-` (proved for every row whose fields are at most 8 bytes long; `make prove` accepts either verdict): the codec of a `bytes` field after the first (its offset is decoded from the header; Z3 needs 5-10 s, at its timeout, and sometimes proves it), and the lookup of a unique index that is not the last one saved (reading it back through the later puts needs two `bytes` keys told apart). Function summaries (gap 1 in `docs/dogfood.md`) would make both whole. On `examples/tables.pure` the 35 generated claims (five tables) take 52 s, almost all of it in the two bounded codec claims.

**`T.valid d`** checks the invariant on a concrete database, in O(n log n): every key in `[P\0, P\1)` is a row key of the right length whose value decodes exactly; every row has each index entry (and unique entries name it); each index holds exactly as many keys as there are rows, so there are no stray entries; and no row id is above the id sequence. The migrator runs it before committing; tests can assert it after any sequence of requests (`app-tables-valid`).

**Reads stay exact.** Every generated function reads through the `db` primitives, so `pure test --reads` and read-set selection (`docs/db.md`) see precisely the keys a lookup or page touched: a `post.get` reads one key, a page reads one rank interval.

## Migrations

A record edit changes the layout, but stored bytes stay as they were. So every table stamps its layout hash in the database, and nothing runs against a database whose stamps differ from the program's tables:

```
(table note-v1 "n" (id int) (owner int) (text bytes) (key id) (index by-owner owner))      ; the layout on disk
(table note "n" (id int) (owner int) (at int) (text bytes) (key id) (index by-owner owner)) ; the new one
(def note-1-2 ((n note-v1)) note (new note (. note-v1 id n) (. note-v1 owner n) 0 (. note-v1 text n)))
(migration notes-add-at (from note-v1) (to note) (via note-1-2))
```

The row function is `((r A)) B` or `((d db) (r A)) B` (`d` is the database before the migration, to fill a field from other tables). The migration expands to `(notes-add-at d)` of type `notes-add-at.result` = `(ok (d db))` or `(taken (index int) (row int))`: it removes A's rows, indexes and stamp, saves `F r` as a row of B for every row of A, carries the id sequence over, and stamps B. Since F is total (every Pure function is), the migration cannot fail on a row; it can only refuse as a whole, when a unique index of B clashes (two old rows mapping to one unique value), and then it names the row and index. A migration is an ordinary function, so tests run it on seeded databases (`tables-migrate-notes`, `tables-migration-refuses-a-clash`), and claims about F are proved like any other.

On a durable database:

```
pure migrate FILES --db DIR            # apply pending migrations, check, commit as one durable transaction
pure migrate FILES --db DIR --check    # report what would run and T.valid every live table; commit nothing
```

`pure migrate` runs every declared migration whose `from` layout is the one stamped and whose `to` is not yet stamped, in declaration order until none applies (so v1 -> v2 -> v3 chains), runs `B.valid` on each table a migration wrote, and commits the result as one transaction, or nothing. Then every live table (one no migration starts from) must be stamped with its own layout or hold no keys at all (then it is stamped); otherwise it refuses: "the database holds another layout and no declared migration leads to this one".

`pure serve --db` makes the same check at startup and refuses to start if a migration is pending or a layout is unknown; it only stamps empty tables (one small commit on a fresh database). Migrations are never run by the server: they are an explicit step, taken after a backup.

**Backups** are logical copies of keys (`docs/backup.md`), so the layout stamps travel with the data: a restored database is checked and migrated like any other. **Bulk import** (`pure backup import`) takes raw entries; after an import, `pure migrate --check` runs `T.valid` over every table, which finds any row the generator of the entries got wrong.

Measured on the sandbox: the three-row example migrates and validates in under 0.1 ms; `pure migrate` adds the program's compile time (about 2 ms for the feed app).

## Limits and next steps

- **One transaction.** A migration runs in the per-call arena and commits once. Each put copies about five 1.2 KB tree nodes, so the 16 GB arena bounds a migration to roughly a million rows written (rows plus index entries). Next: batched migrations that commit every N rows, keyed by the last migrated key, with the old table readable until the switch.
- **Keys are ints.** A natural bytes key (a token, a slug) is a `unique` index next to an int id, as the feed's `token` (session) table does with `by-hash`. This costs one extra lookup.
- **No foreign keys or cascades.** Deleting a user does not delete their posts; the feed tolerates dangling references (it filters on read). A `(references T f)` clause could generate the checks and a claim.
- **Tables cannot be edited in `pure session`** yet: an edit file holding a `(table ...)` form stops the session with "unknown top-level form". Expanding it there needs multi-definition atomic edits (`docs/design.md`, next steps 1).
- **Proof strength.** The app-level session claims of the feed are `bounded-` since sessions became a table (each step is proved whole by the generated `token.*` claims, but Z3 times out on the composition), and "storing one session never changes what another token resolves to", proved over raw keys before, is now a test. Function summaries would restore them.
