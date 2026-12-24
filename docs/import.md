# Importing a Postgres database

Status: built. `lib/pgcopy.pure` (rows as Postgres writes them), `lib/lockbox.pure` (columns a Rails app encrypted with Lockbox), `pure load` (`src/migrate.c`), and `tools/railsschema.py`, which writes typed tables and row functions from a Rails `db/schema.rb`. Checked end to end against Postgres 16 with ciphertexts made by the lockbox gem itself.

Moving an app from Rails to Pure means moving its data once, at cutover. The rows become rows of the program's typed tables, so they go through the same generated `save` as at run time: every unique index, check, rollup, search index and encrypted field is kept by the code that keeps it later, and `T.valid` checks the result.

## The steps

```
python3 tools/railsschema.py ../crux-app/db/schema.rb -o out/crux --pad team_medical_infos.payload=4096
#   out/crux.pure: (table ...) and (def load.T ((d db) (l bytes)) pg.row ...) per table
#   out/crux.sh:   psql \copy of each table's columns, then pure load
cd out && DATABASE_URL=... PURE_HOME=~/pure PURE_DB=/var/lib/pure.new LOCKBOX_KEY_FILE=lockbox.key FIELDS_KEY_FILE=fields.key sh crux.sh
```

1. **Export.** One `\copy (SELECT cols... FROM T ORDER BY pk) TO 'T.copy'` per table in text format, with `DateStyle ISO`, `TimeZone UTC` and hex `bytea`. Take it from a replica or with the app stopped.
2. **Load.** `pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N]` reads each file a line at a time (`-` is standard input), calls the row function, and commits every N rows (default 20000, sooner once a batch has read 64 MB) durably. Before the first row it stamps empty tables (a pending migration refuses the load); after the last it runs `T.valid` over every table. A refused line is printed with its number and reason and skipped; any refusal makes the exit status 1. Each file's line ends with the SHA-256 of what was read, to compare with the export.
3. **Check.** Compare each table's saved count with `SELECT count(*)` and the input hash with `sha256sum T.copy`. `pure migrate FILES --db DIR --check --key ...` reruns `T.valid` at any time.
4. **Round trip.** Each table also gets `dump.T` (a row as a COPY line again, written by the `pg.w-*` writers in `lib/pgcopy.pure`) and `dump.all`. Dumping the loaded database and diffing it with the export names every column the mapping changes; `tools/replay.py` does this for every trace (`docs/porting-equivalence.md`).
5. **Serve** the new directory (`pure serve --db`); keep the Postgres dump until the app has run on Pure for a while.

Load into a new directory: batches before a refusal are committed, so start over from an empty one after fixing a mapping.

## Moving over

`tools/pgmove.py` runs the steps for a whole application and proves the result: nothing in the database may be left out, every row is compared, and writes made after the first load are caught up instead of loaded again.

```
python3 tools/railsschema.py db/schema.rb -o out/app --only ... --drop T.C          # what the program uses
python3 tools/railsschema.py db/schema.rb -o out/rest --only ... --drop T.C --rest  # the same arguments: every table and column that leaves out
APP='lib/search.pure lib/folddata.pure out/app.pure out/app.move.pure out/rest.pure out/rest.move.pure'   # and the libraries the tables use
DATABASE_URL=... python3 tools/pgmove.py export E1 --sql out/app.export.sql --sql out/rest.export.sql --without schema_migrations
python3 tools/pgmove.py load  E1 --db new --app "$APP" --key lockbox=... --key fields=...
python3 tools/pgmove.py check E1 --db new --app "$APP" --key ...
#   later, the old application stopped: only what changed since E1
DATABASE_URL=... python3 tools/pgmove.py export E2 ... ; python3 tools/pgmove.py delta E1 E2 D --join TABLE_WITHOUT_ID
python3 tools/pgmove.py apply D E2 --db new ... ; python3 tools/pgmove.py check E2 --db new ...
```

- **Nothing left behind.** `export` reads the database's own catalog and refuses when a table or a column is in no export. `--rest` writes the tables the application's list leaves out, whole, and a `NAME_rest` table (the id and the columns) for columns dropped from a table that is in it, Lockbox columns decrypted under their own table's name. The program need not load those files to serve; its database keeps their rows.
- **One moment.** All tables are read in one exported snapshot (`pg_export_snapshot`), several at a time. The application can be running.
- **Sequences.** `T.next-id` is one past the highest id loaded, which would hand out again the id of a row deleted last. `load.sequences` moves each table's numbering to its Postgres sequence, and `check.sequences` compares them.
- **The check.** `check.T` reads an export line and compares every column with the stored row, encrypted fields opened: text byte for byte, and a refused line names the table, id and column. With the number of rows equal in every table as well, there is no row too many. `check` exits 0 only when no line, count or sequence differs.
- **What the mapping folds** is reported, not hidden: `folds.txt` counts, for each text, boolean or id column, the rows that are NULL and those that are `""`, `false` or 0 when a column has both (the program reads them alike), and the time columns with digits below a millisecond. Keep the export: it is the archive of those.
- **Catching up.** `delta` merges two exports, both ordered by key, into rows to cut (as they were) and rows to put. `cut.T` refuses when the stored row is not what the older export said, so a delta can be applied only to the database it belongs to. All cuts come before all puts, so a unique value may move from one row to another. A join table without an id is named with `--join` (every column is its key).

`tests/pgmove.py` runs all of it against a Postgres, with edited, deleted and swapped rows; `tools/pgfill.py` fills a scratch database of any size from a schema (escapes, NULLs, extremes, microseconds).

## Row functions

A row function is the app's own mapping, in Pure: `((d db) (line bytes)) pg.row`, where `pg.row` is `(put (d db))`, `(skip)` or `(bad (why bytes))`. It reads columns by position:

| Reader | Column | NULL |
|---|---|---|
| `pg.text l i` | text, varchar, json, jsonb, uuid, float, arrays (`{a,b}` as written): the bytes, unescaped | `""` |
| `pg.int l i` | integer, bigint | `pg.none` (the most negative int) |
| `pg.id l i` | an id or foreign key | 0 (Rails' nil; ids start at 1) |
| `pg.bool l i` | boolean: 1 for `t` | 0 |
| `pg.time l i` | timestamp, timestamptz: ms since the epoch (`lib/time.pure` instants) | `pg.none` |
| `pg.date l i` | date: day number | `pg.none` |
| `pg.fixed l i p` | numeric, float: fixed point with p places (12.50 at 2 is 1250) | `pg.none` |
| `pg.bytea l i` | bytea (hex output): the bytes | `""` |
| `pg.null l i`, `pg.raw l i`, `pg.cols l` | NULL test, the column as written, column count | |

A Lockbox column (`NAME_ciphertext`, base64 of nonce, ciphertext and tag) is opened with `(lockbox.open KEY table column pad text)`: `(ok plain)` or `(bad)`. The primitive behind it, `(decrypt-hkdf384 name salt info value)`, is AES-256-GCM under HKDF-SHA384 of the key the runtime holds for `name`, which is Lockbox's key per table and column; a key file of 64 hex digits (`LOCKBOX_MASTER_KEY`) is decoded as Lockbox does. `pad` is the attribute's padding size (`padding: 4096` for Crux's medical payload), 0 for none. The plaintext then goes into an `(encrypted ...)` field and is encrypted again under Pure's own key (`docs/encryption.md`), so the Lockbox key is needed only for the load.

## What the generator decides

`tools/railsschema.py` maps each column by its schema type: integers, booleans, timestamps, dates and decimals with a scale become `int`; everything else `bytes`; `NAME_ciphertext` becomes an encrypted field `NAME`. A unique index over NOT NULL plain columns becomes `(unique ...)`; other indexes over plain columns (partial, over nullable columns) become non-unique `(index ...)`, and expression indexes (`lower(name)`) are left to the app (a `search` index or a normalised column). A table without an id is keyed by a unique index over NOT NULL integer columns. Column names that would clash with a clause or a generated parameter get a trailing `_`. Each table also gets `T.blank`: a new row as Postgres would make it (the schema's column defaults, `pg.none` for a nullable int without one, `""` for strings), to fill with `(with T (T.blank) (f v)...)`. `--options` makes each nullable column (other than ids, booleans, Lockbox columns and columns a `--clause` names; indexed ones too, and then a unique index over nullable columns stays `(unique ...)`, letting many rows hold none as Postgres does) an `option<int>` or `option<bytes>` field (`docs/tables.md`, Optional fields): its row function reads `\N` as none, `T.blank` has none (or `some` of the column default), and the output loads `lib/list.pure`; checked on a sample schema through `pure load`, where a weight of 0 and a NULL weight come back as `(some 0)` and `none`. `--clause 'T=(CLAUSE)'` adds an app's own clause to a generated table (a search index, a rollup, an index its queries need), so the output stays regenerable (`crux-app-pure/gen.sh`); `--drop T.COLUMN` leaves a column, and the indexes over it, out. Tables hold up to 96 fields (Crux's widest, `gyms`, has 61 columns). The output is a starting point: the app's real tables add checks, rollups and search indexes, and their row functions stay the same shape.

On Crux's schema it writes all 189 tables; the file loads, type checks and compiles in 46 ms (8,399 definitions, sandbox Xeon).

## Measured

Sandbox Xeon, Postgres 16 on the same machine, three Crux tables (`climb_tags_climbs`, `patreon_credentials` with two Lockbox columns, `team_medical_infos` with the padded payload): export and load of 1,100,007 rows in 10.1 s end to end. `climb_tags_climbs` (two ints, composite key, one index): 1,000,003 rows in 4.6 s (217k rows/s); `patreon_credentials`: 100,002 rows in 2.8 s (36k rows/s, Lockbox's key derivation per value dominates); `T.valid` over both 2.4 s. The database directory is 199 MB. The plaintexts (`access-1`, `peanuts`) appear nowhere in the database file; read back under the key, every field, timestamp and padded JSON payload matches what Rails wrote.

A whole database with `tools/pgmove.py`, on the sandbox's 4-core Xeon with Postgres 16 beside it: Crux's schema filled with generated rows, 197 tables, 8,915,551 rows, 3.3 GB in Postgres.

| Step | Time |
|---|---|
| `export -j 4` (4.6 GB of text) | 29 s |
| `load` (every index, check and encrypted field, then `T.valid`) | 10 min 47 s, 13.8k rows/s |
| `check -j 2` (every line, count and sequence) | 2 min 12 s |
| a day's writes later: `export` again | 29 s |
| `delta` (25,800 lines differ) | 10 s |
| `apply` (nothing already loaded is loaded again) | 65 s |
| `check -j 2` | 2 min 13 s |

`load` commits in batches (`--batch`, at most 64 MB of changes each) and reclaims between them, so its own memory stays level; most of the resident size `top` shows is the mapped database file. A `load` that saved nothing leaves out the final `T.valid`.

## Limits

- One process, one row at a time through the program's `save`. `pure backup import` (raw entries, 63M keys in 27 s) is faster but bypasses the generated maintenance of indexes, checks and encryption, so `pure load` does not use it.
- Floats are kept as text (Pure has no floats); arrays as Postgres writes them.
- `T.next-id` alone is one past the highest id loaded; `load.sequences` (Moving over) continues the Postgres numbering exactly.
