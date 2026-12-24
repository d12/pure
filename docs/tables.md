# Typed tables and migrations

Status: built. `(table ...)` with validations (`check` clauses), `(migration ...)` and `(codec ...)` forms (`src/table.c`), their encodings in Pure (`lib/table.pure`), `pure migrate` and the layout check in `pure serve --db` (`src/migrate.c`), the example `examples/tables.pure`, and the feed app (`examples/app/feed.pure`) stored entirely in tables.

The database (`docs/db.md`) is an ordered map from bytes to bytes. Before tables, an app hand-wrote every key prefix, codec, index and mirror, and nothing stopped one `db-put` of an index being forgotten: the feed app had ten prefixes and two mirrors kept in step by hand. A table declares the structure once, and loading expands it into ordinary definitions that maintain it. This is a language/library layer, not part of the web framework (`docs/architecture.md`): nothing in it knows about HTTP.

## The form

```
(table T "P" (field int|bytes)... (key f...) (unique IX f...)... (index IX f...)... (check NAME RULE)...)
(migration M (from A) (to B) (via F))
(codec S)
```

- `T` names the table and its record: `(rec T (field T)...)` is generated, so rows are ordinary records.
- `"P"` is the key prefix (1 to 32 printable bytes). Two tables with the same prefix are two layouts of the same data: an old one and the one a migration leads to.
- Up to 96 fields (Crux's widest table has 61 columns).
- `(key f...)`: one to five `int` fields. A single key is an id; several make a composite key (a join table such as `(follows (from int) (to int) (key from to))`).
- `(unique IX f...)` and `(index IX f...)`: up to 32 indexes of up to 4 fields each. A non-unique index is how has-many works: the posts of an author are the range of one `author` value.
- `(check NAME RULE)`: up to 32 validations, enforced by every save (below).
- `(rollup NAME (by f...) (sum g...) (order count|g))`: a row count and `int` sums per group of rows, kept in step by `save` and `del`, optionally ranked (Rollups, below).
- `(encrypted "KEY" f...)`: `bytes` fields stored encrypted under the runtime's key `KEY`, bound to their table, field and row; reads give the plaintext (`docs/encryption.md`). Not indexable.
- `(search IX s... f...)`: a text search index: `int` scope fields, then the `bytes` fields searched; ranked substring search, every-word search and trigram similarity, kept in step by `save` and `del` (`docs/search.md`). Load `lib/search.pure` and what it loads.

Fields are `int`, `bytes`, `option<int>` or `option<bytes>` (Optional fields, below); nested records, other sums and arrays are not stored (encode them as bytes, or use another table).

Loading the form is pure text expansion (`PURE_SHOW_TABLES=1` prints it): the generated definitions are type checked, compiled, traced, selected and proved exactly like hand-written ones, so tables add no new trusted machinery below the reader. Load `lib/table.pure` with any program that declares a table. Names are global, so a table cannot share a name with a function (the feed app's join table is `follows` because `follow` is a handler, and its sessions table is `token` because `framework/session.pure` owns the `session.` names).

## What a table generates

For `(table post "p" (id int) (author int) (at int) (body bytes) (key id) (index by-author author))`:

| Definition | Meaning |
|---|---|
| `post` (record), `post.saved` (sum: `(ok (d db))`, `(taken (index int))`, and `(invalid (rule post.rule))` if the table has checks) | the row; the result of a save |
| with checks: `post.rule` (sum, a variant per check), `(post.ok d r)`, `(post.ok.NAME d r)`, `(post.rule-name w)`, `(post.rule-index w)` | the validations (below) |
| `(post.get d id)`, `(post.has d id)` | the row (the zero row if absent; its key fields are the given ones), presence |
| `(post.save d r)` | insert or replace by key, maintaining every index; `invalid w` if r fails a check (the first, in declaration order), `taken x` (index x, from 1) if a unique value is held by another row, and then nothing is written. `case` forces the caller to handle each |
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

Pages are arrays built with `db-rank` and `db-nth` (through `table.count-in`, `table.nth-from` and `table.nth-before`, which under `pure serve` log only the range they read: `docs/caching.md`), so no element body contains a loop, and building a page is O(limit log n). On the handler's own snapshot the host keeps each bound's rank and the leaf last read (`dbn_*` in `src/db.c`, 16 entries per run), so a loop of `T.IX.nth d v i` walks to its range once instead of for every row, and logs one interval that widens instead of one per row. The row at the key just answered (`T.nth`) comes from the same leaf, without another walk or log entry: scanning 1.7 million rows by `T.nth` takes about a third of the time. `make db-check` compares 600,000 of these with `db-rank` and `db-nth` and checks that the log holds every interval they depend on. Measured on the Crux port with 8.9 million rows (sandbox Xeon): routes that read thousands of rows through an index got 25-50% faster.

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
| `T.save-checks` | a save that answers `ok` was given a row passing every check (`bounded-` when a check loops: `present`, `chars`, `fn`) | 30-120 ms |

Two kinds are claimed `bounded-` (proved for every row whose fields are at most 8 bytes long; `make prove` accepts either verdict): the codec of a `bytes` field after the first (its offset is decoded from the header; Z3 needs 5-10 s, at its timeout, and sometimes proves it), and the lookup of a unique index that is not the last one saved (reading it back through the later puts needs two `bytes` keys told apart). Function summaries (gap 1 in `docs/dogfood.md`) would make both whole. On `examples/tables.pure` the 35 generated claims (five tables) take 52 s, almost all of it in the two bounded codec claims.

**`T.valid d`** checks the invariant on a concrete database, in O(n log n): every key in `[P\0, P\1)` is a row key of the right length whose value decodes exactly and whose row passes every check; every row has each index entry (and unique entries name it); each index holds exactly as many keys as there are rows, so there are no stray entries; and no row id is above the id sequence. The migrator runs it before committing; tests can assert it after any sequence of requests (`app-tables-valid`).

**Reads stay exact.** Every generated function reads through the `db` primitives, so `pure test --reads` and read-set selection (`docs/db.md`) see precisely the keys a lookup or page touched: a `post.get` reads one key, a page reads one rank interval.

## Validations

ActiveRecord's validations are declared on the model, run on `save`, and fill `errors`, which a controller may or may not look at; `save` returns false and the code carries on. Here a check is a clause of the table, and its failure is a variant of the save's result, so the caller cannot ignore it:

```
(table user "u" (id int) (name bytes) (salt bytes) (pw bytes) (created int) (key id) (unique by-name name)
  (check name-length (len name 1 32)) (check name-chars (chars name "a-z0-9_")))
(table email "e" (id int) (address bytes) (key id)
  (check address-length (len address 3 254)) (check address-at (fn email-has-at)))
(def email-has-at ((e email)) (> (bytes.index-of-byte (. email address e) 64) 0))
```

| Rule | Holds when | Rails |
|---|---|---|
| `(len f lo hi)` | the `bytes` field's length is in [lo, hi] | `length:`, `presence:` on strings (lo = 1) |
| `(range f lo hi)` | the `int` field is in [lo, hi] | `numericality:` with bounds (fields are typed, so "is a number" is the type) |
| `(present f)` | the `bytes` field has a byte that is not ASCII whitespace | `presence:` (`blank?`) |
| `(chars f "a-z0-9_")` | every byte is in the set (`x-y` is a range; compiled to a 32-byte bitmap) | `format: { with: /\A[a-z0-9_]*\z/ }` |
| `(fn F)`, `(fn-db F)` | `(F r)` (or `(F d r)`, reading the database) is non-zero | `validate :method`; a `fn-db` check can test another table (that a referenced row exists) |
| `(unique IX f...)` | (an index, not a check) no other row holds the value | `uniqueness:`, without Rails' race: the check and the write are one transaction |

`save` runs the checks in declaration order before the unique indexes and answers `(invalid (rule T.rule))` for the first that fails, writing nothing. `T.rule` is a sum with one variant per check, so a handler maps each to its message with a `case`, and adding a check makes every such `case` fail to compile until it handles the new rule:

```
(def user-error ((w user.rule)) bytes (case user.rule w (name-length () "name: 1-32 bytes") (name-chars () "name: a-z 0-9 _")))
(case user.saved (user.save d u) (invalid (w) (err d 400 (user-error w))) (taken (x) (err d 409 "name taken")) (ok (d2) ...))
```

`(T.ok d r)` runs all checks without saving (Rails' `valid?`), `(T.ok.NAME d r)` one of them, and `(T.rule-name w)` gives a check's name as bytes for generic error bodies. A table without checks generates none of these, and its `T.saved` has no `invalid` variant.

**Writes are values, so a failed second save is a rollback.** The feed's signup saves the user, then the email; if the email fails its check, the handler answers with the database it was given, and the user row is gone with the rest. There is no transaction to forget to open.

**Guarantees.** `T.save-checks` (generated) proves that a save answering `ok` was given a row passing every check, for every database. With `T.codec-F` (the stored row decodes to the row saved) and `T.save-stays-inside` (nothing else writes the table's keys), every row written through `save` passes. Rows can still arrive another way: a migration (which saves through B's `save`, so a row its function maps to an invalid one refuses the whole migration, naming the row and the check), a raw `db-put`, a backup import, or a `fn-db` check whose other table changed later (a deleted user under a post that checked its author). `T.valid` checks every stored row against every check, so `pure migrate --check` (and the feed's `app-tables-valid`) finds all of them. Checks do not change the layout: adding one needs no migration, and `pure migrate --check` reports the rows that the new rule rejects.

Loops in a check (`present`, `chars`, any loop in a `fn`) are abstracted per occurrence by the prover, so `T.save-checks` for such a table is claimed `bounded-` (every field up to 8 bytes); `len` and `range` alone give the full claim.

## Rollups

Crux's leaderboards, analytics and counter caches are SQL `GROUP BY`s and `counter_cache` columns. A rollup is the table keeping that aggregate itself, in the same database value as the rows, so it can never disagree with them:

```
(table send "s" (id int) (gym int) (user int) (climb int) (day int) (points int) (key id)
  (rollup per-climb (by climb))                              ; counter cache: sends of a climb
  (rollup board (by gym user) (sum points) (order count))    ; leaderboard per gym, most sends first, ties by user id
  (rollup daily (by gym day user))                           ; what a window of days sums
  (rollup per-day (by gym day) (sum points)))                ; analytics: sends and points per day
```

`(by f...)`: one to four `int` fields, the group. `(sum g...)`: up to eight `int` fields summed per group (the row count is always kept). `(distinct g)`: also the number of distinct values of the `int` field `g` among the group's rows (SQL's `COUNT(DISTINCT g)`), in the group's `distinct` field. `(order count)`, `(order distinct)` or `(order g)`: the groups sharing all but the last `by` field are also kept sorted by that aggregate, largest first, ties by the last `by` field ascending. Each rollup generates:

| Definition | Meaning |
|---|---|
| `T.R` (record: `key`, `count`, each sum) | one group; `key` is its last `by` value |
| `(T.R.get d by...)` | the group (count 0 if no row is in it) |
| `(T.R.range d prefix... lo hi)`, `(T.R.total d prefix... lo hi)` | the groups whose last `by` value is in `[lo, hi)`, in order (days of a chart), and their totals (`key` = number of groups) |
| `(T.R.groups d prefix...)` | how many groups have rows |
| with order: `(T.R.top d prefix... limit)`, `(T.R.place d by...)` | the leaderboard's first `limit` groups; a group's place (1 = first, 0 if it has no rows), in O(log n) |

Keys, inside the table's index range: `P \1 x \0 by...` → `be64 count, be64 sums...` (a group with no rows has no key, so `groups` and `range` see only live groups), and with an order `P \1 x \1 prefix desc(value) last` → `""`, where `desc(v)` is the key encoding of `~v`, so larger values sort first without overflow at `MIN`. `save` takes the old row's contribution out of its group and adds the new row's, moving the order entry; `del` takes it out. These writes are a handful of puts per rollup (`lib/table.pure`, `table.roll`).

**Rolling windows.** Crux's boards cover the last 7, 30 or 365 days. A window is not a group, so the app sums one: `(rollup daily (by gym day user))` has one group per (day, user) with sends, and `examples/rollup.pure`'s `window` reads the days of the window with `per-day.range`, the users of each day with `daily.range`, and each user's total with `daily.get`. The work is proportional to the (day, user) pairs in the window, not to the sends. All-time and calendar-period boards (`(by gym month user)`) need no app code: `top` and `place` answer them directly.

**Guarantees.** `T.valid` rebuilds every rollup from the rows into an empty database and compares the two key ranges entry by entry, so a stray or stale group is found (`rollup-detects-drift` deletes one group key and checks that `T.valid` fails). The rollup upkeep is seen by proofs as an opaque database (`table-roll-opaque`, a summary with post `1`); `save` writes it before the row, its unique entries and the id sequence, so `T.save-has`, `T.save-finds-IX`, `T.del-removes`, the codec and check claims still prove; `T.save-stays-inside` and `T.del-stays-inside` are not generated for tables with a rollup or a search index.

**Cost.** Sandbox Xeon, `pure run`, one arena transaction, 100,000 sends over 50 gyms and 5,000 users: saving a row with three rollups (counter, ordered board, daily) takes 20.8 µs against 4.0 µs for the same table without them (about 5.5 µs per rollup, mostly the order entry's delete and put); `top 10` plus one user's `place` takes 6.8 µs.

**Distinct counts.** `(rollup climbers (by gym) (distinct user))` counts the climbers who sent at a gym, a repeat send counting once. It keeps one more key per (group, value), `P \1 x \2 by... g` → `be64` rows with that value, and moves the group's `distinct` by one when a value's first row arrives or its last row goes; `T.valid` rebuilds these too. `(rollup reach (by gym climb) (distinct user) (order distinct))` ranks a gym's climbs by how many climbers sent them (`examples/rollup.pure`). `total` sums `distinct` over the groups in the range, which is not the distinct count of the range.

**Not covered.** Minimum and maximum are not maintainable by adding and subtracting; use an ordered index. Aggregates over fields of other tables (a setter's likes, through the climb) need the value copied onto the row, or a job.

## References and cascades

`(references NAME f T)` in a table C says that C's int field `f` holds the key of a row of table T (a single int key). `(references NAME f T optional)` also accepts 0 as "none". It generates:

| Definition | Meaning |
|---|---|
| a check `NAME` | `C.save` answers `(invalid NAME)` unless T has the row (or, when optional, `f` is 0); `C.valid` checks every row |
| an index `NAME` on `f` | `C.NAME.count d id`, `C.NAME.nth d id i`, `C.NAME.before/after`: the rows that name one parent (Rails' `has_many`) |
| `C.NAME.parent d r` | the parent row (Rails' `belongs_to`) |
| `C.NAME.drop-all d id` | deletes, through `C.del`, every row naming `id` |
| `C.NAME.unset-all d id` | sets `f` to 0 on every row naming `id` (optional references whose field is in no unique index) |
| claim `C.NAME.save-parent` | a save that succeeds leaves a stored row whose parent exists |

`(has C NAME cascade|nullify|restrict)` in T says what `T.del` does to C's rows whose reference NAME names the row (Rails' `dependent: :destroy`, `:nullify`, `:restrict_with_error`):

- `cascade`: they are deleted with `C.del`, so C's own `has` clauses apply in turn (deleting a person deletes their posts and the posts' notes).
- `nullify`: their field becomes 0. The reference must be optional.
- `restrict`: `T.del` leaves the database unchanged while any exist. `T.blocked d id` answers 0, or which `has` clause (counted from 1) blocks, so a handler can say why before it deletes.

The dependent rows are handled first and the row's own delete comes last, so `T.del-removes` is still proved (with `restrict`, as "blocked, or removed"). `T.del-stays-inside` is not generated for a table with `cascade` or `nullify`, since its delete now writes other tables. A table cannot cascade into itself (that would be recursion): a tree of rows (replies to comments) uses `nullify` or `restrict` and deletes level by level in the app. Neither clause changes the bytes rows and entries occupy except for the reference's index, which is part of the layout like any index.

`examples/references.pure` (teams, people, posts and notes) tests each mode and proves every generated claim: 27 claims in 12 s (with the libraries it loads) on the sandbox Xeon, the longest `person.del-removes` (5.4 s, two cascades and a nullify as opaque summaries).

## Optional fields

A nullable column is `(f option<int>)` or `(f option<bytes>)`, the `option<T>` sum of `lib/list.pure` (load it before the table). `none` is its own value, so a height of 0, an empty bio or a `MIN` timestamp is never mistaken for "no value", and every reader has to say what none means: `case`, or `option.get` with a default.

```
(table climber "c" (id int) (name bytes) (height option<int>) (bio option<bytes>) (gym int) (key id) (index by-gym gym))
(case option<int> (. climber height r) (none () "-") (some (h) (bytes.concat (bytes.format-int h) " cm")))
```

An optional field is stored like a `bytes` field: empty for none; for `option<int>` the 8-byte value, for `option<bytes>` a 1 byte and then the value. The zero row (`T.get` of an absent key) has every optional field none. Its codec claim (`bounded-T.codec-f`) states that none comes back as none and some as the same value; on `examples/optional.pure` the `option<int>` one is proved and the `option<bytes>` one is proved for values up to 8 bytes, like every bytes field after the first.

An index or unique index may name optional fields. Its functions take the option (`(climber.by-height.count d (make option<int> none))`), and in its keys none is one byte `\0` and a value is `\1` and the value's key, so none sorts before every value and the first byte tells how the rest reads. A unique index treats none as Postgres treats NULL: any number of rows may hold none (each such row's entry ends with its own key), and looking up none finds no row (`T.has-I` answers 0); `T.save-finds-I` is claimed for rows with a value in every optional field of the index. An optional field cannot be a key, nor be named by a search, rollup, reference, encryption or one of the built-in checks (each wants a plain `int` or `bytes`); a `(check NAME (fn F))` sees the whole record and can test it. Changing a field between `int` and `option<int>` changes the layout, so it takes a migration. `examples/optional.pure` has the tests and claims.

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

`pure serve --db` makes the same check at startup and refuses to start if a migration is pending or a layout is unknown; it only stamps empty tables (one small commit on a fresh database). Migrations are never run by the server: they are an explicit step, taken after a backup. Against a database served over the network, `pure migrate --primary HOST:PORT` runs them under the primary's commit lock and stops application servers still on the old program (`docs/db-server.md`, Migrations through the primary).

**Backups** are logical copies of keys (`docs/backup.md`), so the layout stamps travel with the data: a restored database is checked and migrated like any other. **Bulk import** (`pure backup import`) takes raw entries; after an import, `pure migrate --check` runs `T.valid` over every table, which finds any row the generator of the entries got wrong.

Measured on the sandbox: the three-row example migrates and validates in under 0.1 ms; `pure migrate` adds the program's compile time (about 2 ms for the feed app).

### Batched migrations

A migration runs in one arena and commits once, which bounds it to about a million rows written and holds the whole copy in memory. `(batch N)` as a migration's last clause makes `pure migrate` run it in steps instead:

```
(table user-v1 "u" (id int) (name bytes) (email bytes) (key id))
(table user "U" (id int) (name bytes) (email bytes) (handle bytes) (key id) (unique by-email email))
(migration users-v2 (from user-v1) (to user) (via user-1-2) (batch 5000))
```

1. **Copy.** Rows of A go through F into B, N rows per durable transaction, a cursor kept under A's prefix (`M.next d n`, `M.cursor`, `M.left`). A is not touched and stays stamped, so the old program still reads it; B's rows go under B's own prefix, which is why `(batch N)` needs A and B under different prefixes. The copy assumes A does not change meanwhile: stop the writers first, as for any migration.
2. **Check and switch.** `B.valid` runs over the copy, then one small transaction (`M.switch`) carries the id sequence over, stamps B, and removes A's stamp and the cursor. From here the new program runs.
3. **Sweep.** A's old keys are deleted N at a time (`M.sweep-from`), unless a live table has taken A's prefix back.

A refusal (a unique clash or a failed check on some row, or `B.valid` failing) sweeps B's partial copy away (`M.sweep-to`, `M.forget`), so the database is as it was before the migration and the message names the row as before. Every step keeps its state in the database, so a killed `pure migrate` resumes where it stopped ("resuming"). `pure migrate --check` reports a batched migration as "would run in batches" without running it. The migration function `(M d)` is unchanged: tests still run the one-shot version (`examples/batched.pure`).

Measured on the sandbox Xeon, 400,000 rows (`pure load` from a COPY file, then a new table with a unique email index and a check): one-shot, 20.9 s and 9.2 GB peak memory; `(batch 5000)`, copied in 80 transactions in 2.7 s, `user.valid` 0.3 s, old keys swept in 0.6 s, 453 MB peak. A refusal on the last row unwound the copy and left `user-v1` valid; a migrate killed after 1.2 s resumed and finished.

## Codecs for sums: `(codec S)`

Tables store records. Some stored values are sums: a queued job is one of the app's job kinds (`lib/jobs.pure`), a column may hold one of several shapes. `(codec S)`, after `(sum S ...)` whose variant fields are `int` or `bytes`, generates:

| Definition | Meaning |
|---|---|
| `(S.kind v)` | the variant's id: 48 bits of BLAKE3 over the sum's name, the variant's name and its fields' names and types (bit 47 set, so never a small hand-picked number) |
| `(S.args v)`, `(S.V.args fields...)` | the fields: a header of 8 bytes per field (an `int`, or a `bytes` field's end offset), then the `bytes` contents |
| `(S.dec kind args)` | `S.decoded` = `(ok (v S))` or `(unknown)`: unknown unless `kind` is a variant's and `args` decodes exactly (end offsets nondecreasing from the header's end, the last one the length) |
| `(S.enc v)`, `(S.of b)` | kind and args in one bytes value, and back |
| claims `S.roundtrip-V-F` | for all field values, `S.V.args` decodes back to V with field F unchanged |

An id is not the variant's position, so reordering variants or adding one changes nothing stored. Changing a variant's fields gives it a new id, so a value written by the old program decodes as `unknown`, never as the new shape (a job of the old shape goes to the dead set rather than running with misread arguments). Ids are checked for collisions across every codec in the program at load. `case` on the decoded value makes every variant's handler mandatory: the feed's `perform` does not compile until a new job kind is handled.

Claims (sandbox, Z3 fallback): a variant with at most one `bytes` field is proved whole (0.1-550 ms). With two, the `bytes` fields' claims are `bounded-` (about 11 s each), like a table's later `bytes` fields. With three or more, or more than 5 fields, no field claims are generated: Z3 answers unknown even for lengths up to 8, so those variants rest on tests (`mailer-roundtrip`) until function summaries.

## Limits and next steps

- **One transaction, unless batched.** A migration without `(batch N)` runs in the per-call arena and commits once; each put copies about five 1.2 KB tree nodes, so the 16 GB arena bounds it to roughly a million rows written. `(batch N)` lifts that (Batched migrations).
- **Keys are ints.** A natural bytes key (a token, a slug) is a `unique` index next to an int id, as the feed's `token` (session) table does with `by-hash`. This costs one extra lookup.
- **References are checked at save, not at every write.** `C.write` (what `unset-all` and migrations use) skips checks; `C.valid` finds a dangling reference. Cascades run in the deleting transaction, so deleting a parent with a million dependent rows is bounded by the arena like a migration.
- **Validations report one rule.** `save` answers the first failing check; a form that wants every error at once calls each `T.ok.NAME`. Messages live in the app (a `case` over `T.rule`), not in the table, so there is no i18n of them yet.
- **Editing tables in `pure session`.** A `(table ...)` form in an edit file is one edit of every definition it expands to: all are installed together, after checking them with every existing user, or none is (`examples/tables.edits`: adding an index reruns the 8 tests that ran a changed definition; dropping a field that tests read is rejected with the store unchanged). Since the store has no deletions, a definition the old declaration generated and the new one does not (a dropped index's lookups) stays, and an edit that leaves it ill-typed is rejected. `migration`, `codec` and `cached` forms are not editable in a session yet (each registers state outside the store); they are rejected and the store is unchanged.
- **Proof strength.** `T.valid` is a loop over the table and cannot be assumed by a claim, so tables generate its useful pieces as hypotheses: `T.IX.sound d v ...` for each unique index (an entry for `v`, if any, names an existing row whose key and indexed fields match) and `T.fresh d` for a single-key table (no row at `T.next-id`). The feed's `app-logout-ends-session` and `app-sessions-independent` are proved with them. "Storing one session leaves another token's row unchanged" is still out of reach of the own solver (the query has 35 array equalities); the `app-logout` test checks it.
