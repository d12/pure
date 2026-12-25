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
2. **Load.** `pure load FILES --db DIR --rows FN=PATH... [--key NAME=FILE]... [--batch N] [--no-valid]` reads each file a line at a time (`-` is standard input), calls the row function, and commits every N rows (default 20000, sooner once a batch has read 64 MB) durably. Before the first row it stamps empty tables (a pending migration refuses the load); after the last it runs `T.valid` over every table (`--no-valid` leaves that out, for a small load into a large database whose rows something else checks). A refused line is printed with its number and reason and skipped; any refusal makes the exit status 1. Each file's line ends with the SHA-256 of what was read, to compare with the export.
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

### The last catch-up, in seconds

`delta` and `check` read everything, twice, while the old application is stopped. `follow` reads what changed:

```
DATABASE_URL=... python3 tools/pgmove.py follow E1 E2 --sql ... --sql ... --db new --app "$APP" --key ...   # E2 is what the next follow starts from
```

- **What changed** comes from Postgres itself. Every row version carries the transaction that wrote it (`xmin`), and `export` keeps the oldest transaction still open in its snapshot (`horizon`): a version older than that was in the export, so only `age(xmin) <= age(horizon)` is read. That takes a scan of each table, but nothing leaves Postgres except the rows written since. No trigger, publication or replication slot is added to the database.
- **What was deleted** leaves no version behind. After the changed rows are cut from the Pure database, each table's count must equal Postgres's count of unchanged rows; only for a table where it does not are the ids read, and `gap.T` names the rows that are gone.
- **It ends in a check**: every row written is compared column by column, and every table's count and every sequence, against the same snapshot. Rows that did not change were compared by the full `check` of the export it started from, so run that once before.
- Run it as often as wanted with the application up (each run leaves less for the next), then once more with it stopped. A run that is interrupted is run again from the same `E1`.
- The horizon is a transaction id: `follow` needs the same Postgres server the export read (or a physical replica), not a dump restored elsewhere, and a horizon less than 2 billion transactions old.

## Going back

After the switch, new writes land only in the Pure database. `back` carries them to the Postgres the application came from, so that the old application can be started again without losing them:

```
DATABASE_URL=... python3 tools/pgmove.py back STATE --db new --app "$APP" --key ... --cols out/app.back.tsv --start   # after the last follow, before the program starts
DATABASE_URL=... python3 tools/pgmove.py back STATE --db new --app "$APP" --key ... --cols out/app.back.tsv           # every minute, beside the running program
```

- `pure changes` (`docs/query.md`) hands the generated `back.row` each key committed since the last run, and `back.row` answers with the row as it is now, or that it is gone, or a table's id numbering. The rows and the commit they stand for (schema `pure_back`) are written in one Postgres transaction. A run that fails or is repeated therefore changes nothing it should not: rows are states, not steps.
- Only a column whose value differs *as the program reads it* is written. A row the program never touched keeps its microseconds and its NULLs; a column it did change gets the program's value.
- Lockbox columns are sealed again under the Lockbox key (`lockbox.seal`: the `encrypt-hkdf384` primitive, with the attribute's padding), so the Rails app opens them. `OUT.back.tsv`, written by the generator, says which columns go where.
- Triggers and foreign keys are off while it writes (`SET session_replication_role = replica`, which the database user must be allowed to do: `--start` tries it), since rows arrive in key order, not in the order they were made. A row that Postgres refuses (a constraint the program doesn't have) is named, everything else is written, and the run exits 1 without moving on, so the next run tries again. Foreign keys that lead nowhere are printed as notes.
- Exit status 3: the log no longer reaches back to the last run (`back` was off for a long time), or the database was restored to an earlier commit. `--all` compares every row instead of the changed ones.
- Tables only the program has are not carried. Neither is anything outside the tables, such as waiting background jobs: that is the application's to do (`crux-app-pure/jobsback.rb` for Sidekiq).
- `check STATE_EXPORT --only out/app.back.tsv` compares a fresh export with the Pure database afterwards, both stopped.

`tests/pgmove.py` runs all of it against a Postgres, with edited, deleted and swapped rows; `tools/pgfill.py` fills a scratch database of any size from a schema (escapes, NULLs, extremes, microseconds).

## Row functions

A row function is the app's own mapping, in Pure: `((d db) (line bytes)) pg.row`, where `pg.row` is `(put (d db))`, `(skip)` or `(bad (why bytes))`. It reads columns by position:

| Reader | Column | NULL |
|---|---|---|
| `pg.text l i` | text, varchar, json, jsonb, uuid, float, arrays (`{a,b}` as written): the bytes, unescaped | `""` |
| `pg.int l i` | integer, bigint | `pg.none` (the most negative int) |
| `pg.id l i` | an id or foreign key | 0 (Rails' nil; ids start at 1, and a 0 that is there is kept as 0) |
| `pg.bool l i` | boolean: 1 for `t` | 0 |
| `pg.time l i` | timestamp, timestamptz: ms since the epoch (`lib/time.pure` instants) | `pg.none` |
| `pg.date l i` | date: day number | `pg.none` |
| `pg.fixed l i p` | numeric, float: fixed point with p places (12.50 at 2 is 1250) | `pg.none` |
| `pg.bytea l i` | bytea (hex output): the bytes | `""` |
| `pg.null l i`, `pg.raw l i`, `pg.cols l` | NULL test, the column as written, column count | |

A Lockbox column (`NAME_ciphertext`, base64 of nonce, ciphertext and tag) is opened with `(lockbox.open KEY table column pad text)`: `(ok plain)` or `(bad)`. The primitive behind it, `(decrypt-hkdf384 name salt info value)`, is AES-256-GCM under HKDF-SHA384 of the key the runtime holds for `name`, which is Lockbox's key per table and column (`(encrypt-hkdf384 name salt info value)` seals a value the same way, for Going back); a key file of 64 hex digits (`LOCKBOX_MASTER_KEY`) is decoded as Lockbox does. `pad` is the attribute's padding size (`padding: 4096` for Crux's medical payload), 0 for none. The plaintext then goes into an `(encrypted ...)` field and is encrypted again under Pure's own key (`docs/encryption.md`), so the Lockbox key is needed only for the load.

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
