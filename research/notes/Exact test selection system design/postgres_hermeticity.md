# Can a real PostgreSQL be hermetic for tests? Measured on the Crux schema

Hands-on experiments, 2026-12-13. PostgreSQL 15.19 in the dev image (`bin/docker-dev`), Crux schema taken by `pg_dump` from `postgres_test` (read-only). Scripts and raw output: `experiments/exact-tests/postgres/` (`results/*.txt`, `*.json`). Everything below is measured unless marked **(not measured)** or **(background)**.

## Takeaway

- **Yes, with a template clone plus eight disciplines.** A 40-statement mixed workload run twice from `CREATE DATABASE … TEMPLATE` clones gave identical query results and an identical sorted dump of all 191 tables and 188 sequences once every mitigation was on. With none on, 12 of 40 statements and 3 tables differed.
- **Reset is cheap.** On the dev cluster (`fsync=off`): rollback 0.06 ms, clone of the 19 MB empty-schema database 24–28 ms, clone of a 103 MB seeded one about 150 ms, `TRUNCATE` of all tables 87 ms, schema reload 350–470 ms. With default durability (`fsync=on`), a `WAL_LOG` clone is 45–63 ms but `FILE_COPY` is 180 ms and `TRUNCATE` 410–480 ms.
- **Rollback is a logical reset only.** Sequences keep advancing (the "empty" `postgres_test` had 162 of 188 sequences advanced, highest 14,336) and dead tuples stay in the heap (9–10 files differ from the template after one rolled-back `INSERT`). Rollback plus `setval` of every sequence was enough for the harness to match a fresh clone, as long as nothing reads physical order.
- **Only a `FILE_COPY` clone is byte-identical** (0 of 1,627 files differ). A `WAL_LOG` clone is logically identical but 1,230 files differ in bytes.
- **Postgres has no fake clock and no seedable UUIDs.** `now()`, `clock_timestamp()` and `gen_random_uuid()` must be fed from the application (frozen clock, client-side ids). `setseed` fixes `random()` only.
- **Table-level read/write sets per test are available for about 4 ms per example**, from `pg_stat_user_tables` + `pg_stat_xact_user_tables`, with no change to the specs. Ten small Crux spec files touched 2–26 of 191 tables (1–14%). Column- and row-level sets are only partly available.

## Environment

| Item | Value |
|---|---|
| Server | PostgreSQL 15.19, shared dev cluster on port 5432: `fsync=off`, `synchronous_commit=off`, `full_page_writes=off`, `autovacuum=on`, `shared_buffers=128MB`, `max_parallel_workers_per_gather=2`, `jit=on`, 4 cores |
| Second cluster | Private `initdb` on port 5544 (container `/tmp`, destroyed afterwards): default durability (`fsync=on`), `autovacuum=off`, `pg_stat_statements` + `auto_explain` preloaded, `wal_level=logical` |
| Crux schema | 191 tables, 607 indexes, 188 sequences, 168 foreign keys, extensions `pg_trgm`, `unaccent`, `fuzzystrmatch`; collation `C.UTF-8` (libc) |
| Empty-schema database | 19.2 MB on disk (user heaps 5.0 MB, indexes 13 MB, sequences 1.5 MB; system catalogs 12 MB) |
| Seeded template (`seed.sql`) | 33.4 MB: 2,000 users, 50 gyms, 200 gym_walls, 5,000 climbs, 5,000 climb_sessions, 50,000 sends. Largest tables: sends 8.7 MB, climbs 3.4 MB, users 1.0 MB |
| Harness template | 103 MB: seed plus sends inflated to 500,000 rows (so parallel plans are chosen) |

## Experiment 1: cost of resetting to a fixed state

Medians in ms. (a) n=500, (b) n=10, (c) n=5, (d) n=3. Script: `exp1_reset.rb`, `exp1b_restore_and_physical.sh`.

| Reset method | dev cluster, `fsync=off` (empty / seeded) | private cluster, `fsync=on` (empty / seeded) |
|---|---|---|
| (a) `BEGIN` + `ROLLBACK`, empty transaction | 0.07 / 0.06 | 0.08 / 0.07 |
| (a) `ROLLBACK` after a 9-statement workload (workload itself 1.36 / 1.33) | 0.06 / 0.06 | 0.07 / 0.07 |
| (a) `ROLLBACK TO SAVEPOINT` after the same workload | 0.06 / 0.07 | 0.06 / 0.07 |
| (b) `CREATE DATABASE … TEMPLATE`, default strategy (`WAL_LOG`) | 27.6 / 38.4 | 46.9 / 60.5 |
| (b) `… STRATEGY WAL_LOG` | 28.0 / 37.2 | 44.7 / 63.4 |
| (b) `… STRATEGY FILE_COPY` | 24.2 / 28.7 | 179.4 / 186.4 |
| (b) first connect + query on the clone | 3.3–3.9 / 2.9–4.8 | 4.4–6.0 / 5.2–6.3 |
| (b) `DROP DATABASE` (after `WAL_LOG` / after `FILE_COPY`) | 8.0 / 7.4 (empty), 8.6 / 8.5 (seeded) | 16.1 / 118.2 (empty), 16.4 / 126.2 (seeded) |
| (c) `TRUNCATE` all 189 tables `RESTART IDENTITY CASCADE`, one statement | 87.0 / 87.6 | 475.6 / 409.5 |
| (c) same, without `RESTART IDENTITY` | 71.1 / 73.4 | 452.5 / 446.9 |
| (c) `DELETE FROM` only the 5 tables the workload dirtied | 7.4 / 7.7 | 8.9 / 8.9 |
| (d) `psql -f` plain-SQL schema (522 KB) into a new database | 460 | not measured |
| (d) `psql -1 -f` (single transaction) | 454 | not measured |
| (d) `pg_restore` custom format, `-j1` / `-j4` | 476 / 365 | not measured |
| (d) schema + seed rows: `psql -f` / `pg_restore -j4` | 639 / 399 | not measured |
| (d) `CREATE DATABASE … TEMPLATE template0` alone (not included in the load times above) | 20–23 | not measured |
| (d) `rails db:schema:load` via `DATABASE_URL` (Rails boot alone is 991) | 2,249–2,436 | not measured |
| Clone of the 103 MB harness template, `FILE_COPY` (from experiment 3) | 150.6 | not measured |

Observations:

- Clone cost is nearly flat in data size at this scale: 19 MB to 33 MB adds 4–10 ms; most of the cost is the 1,627 files.
- `FILE_COPY` forces checkpoints, so with `fsync=on` it is 4x slower than `WAL_LOG` and makes `DROP` 7x slower. With `fsync=off` it is the fastest.
- The template must have no open session: `CREATE DATABASE` failed with `source database "hermetic_tpl_empty" is being accessed by other users` when one connection was left open.

### Does each method restore the same state?

Compared against the template: sorted rows of every table, plus `last_value` of every sequence.

| Reset method | Rows identical | Sequences identical | Files byte-identical |
|---|---|---|---|
| Fresh clone, `FILE_COPY` | yes | yes | yes: 0 of 1,627 files differ (md5 after `CHECKPOINT`) |
| Fresh clone, `WAL_LOG` | yes | yes | no: 1,230 of 1,627 files differ |
| Workload in a transaction + `ROLLBACK` | yes | **no**: `gyms_id_seq` 50 → 51, `climbs_id_seq` 5000 → 5001, `sends_id_seq` 50000 → 50002 | no: 9–10 files differ after one rolled-back `INSERT` into users (heap, its 5 indexes, `users_id_seq`); `VACUUM` then also changes `pg_class` and `pg_statistic` |
| `ROLLBACK` + `setval` of every sequence to the template value | yes | yes | no (dead tuples remain) |
| Committed workload, then `DROP` + re-clone | yes | yes | yes with `FILE_COPY` |
| Committed workload + `TRUNCATE` all (empty template) | yes | **no** (sequences stay advanced) | not measured |
| Committed workload + `TRUNCATE … RESTART IDENTITY` (empty template) | yes | yes | not measured |
| Committed workload + `DELETE FROM` dirty tables | yes | **no** | not measured |

Sequences do not reset under rollback. Evidence from the existing test database: after the suite's rollbacks `postgres_test` held 0 users and 0 gyms, yet 162 of 188 sequences had advanced (`climb_lists_id_seq` at 14,336). `pg_dump` copies those values, so a "schema-only" restore of a test database is not a clean state either.

## Experiment 2: where Postgres is not a function of (logical state, queries)

Each row is two runs from the same logical state (verified equal by sorted dump where noted). Script: `exp2_violations.rb`, output `results/exp2.txt`.

| # | Hazard | Reproduced? Output run A vs run B | What removes it (verified) |
|---|---|---|---|
| 1a | Row order after a logical no-op `UPDATE gyms SET name = name WHERE id IN (1,2)` | yes: `SELECT id FROM gyms LIMIT 5` → `1,2,3,4,5` vs `3,4,5,6,7` | `ORDER BY id` |
| 1b | Then `VACUUM` + another no-op update (freed slot reused) | yes: `1,2,3,4,5` vs `5,3,4,6,7` | `ORDER BY id` |
| 1c | `ORDER BY poster_id` with ties, one tied row moved by a no-op update | no: both `10,20,30,40,…` (plan was an index scan) | not needed here |
| 1d | Same tied `ORDER BY`, index scan vs seq scan + sort | yes: `10,20,30,40,2000,4000` vs `30,10,4000,20,2000,40` | unique tie-breaker `ORDER BY poster_id, id` |
| 6 | Planner statistics: same rows before vs after `ANALYZE` (seq scan → index scan) | yes: `SELECT id FROM sends WHERE user_id IN (3,4) LIMIT 6` → `154,1231,2154,…` vs `154,2154,4154,…` | `ORDER BY`; or `ANALYZE` in the template with autovacuum off |
| 2a | Serial id after an earlier rolled-back insert | yes: id 51 vs 52 | `ALTER SEQUENCE … RESTART WITH`, or clone |
| 2b | Serial id after `INSERT … ON CONFLICT DO NOTHING` that inserted nothing | yes: id 51 vs 52 | same |
| 3a | `now()`, `clock_timestamp()` | yes | pass timestamps as bind parameters from a frozen application clock |
| 3b | Faking the clock in the database: a `now()` function ahead of `pg_catalog` in `search_path` | partly: explicit `now()` returns the fake; `CURRENT_TIMESTAMP`, `transaction_timestamp()`, `'now'::timestamptz`, `clock_timestamp()` and a `DEFAULT CURRENT_TIMESTAMP` column still read the real clock | none inside Postgres |
| 4a | `random()` | yes | `SELECT setseed(0.42)` per session |
| 4b | `ORDER BY random()` in two sessions seeded alike with the same number of prior draws | no (identical) | reseed before the statement if draw counts can differ |
| 4c | `gen_random_uuid()` after `setseed` in both sessions | yes, still different | client-side ids, or `md5(random()::text)::uuid` after `setseed` |
| 4d | `TABLESAMPLE BERNOULLI (1)` after `setseed` | yes: 460 vs 503 rows | `REPEATABLE (7)` |
| 5a | `xmin` of a new row in two fresh clones | yes: 279673 vs 279674 (xid counter is cluster-wide) | never select system columns |
| 5b | `txid_current()`, `pg_backend_pid()` | yes | don't read them |
| 5c | oid of a table created during the run | yes: 211771 vs 211774 | refer by name |
| 5d | `ctid` of a new row when an earlier test was rolled back (sequence repaired) | yes: `(1,4)` vs `(1,7)` | don't read `ctid` |
| 5e | Unordered `SELECT` after identical statements; run B had an earlier rolled-back bulk insert and a `VACUUM` ran mid-test in both | yes: `t1,t2,…,t6` vs `t2,t3,…,t7` (sorted dumps equal) | `ORDER BY`; or reset by clone instead of rollback |
| 7 | Collation: same rows in an ICU `en-US` database vs a `C` database | yes: `_x < a b < ab < apple < Banana < …` vs `Banana < Zebra < _x < a b < …` | fix the template's collation (clones inherit it) or `COLLATE "C"` |
| 8a | Parallel seq scan row order, 12 executions in one session | yes: 12 distinct orders | `max_parallel_workers_per_gather = 0` (1 distinct order), or `ORDER BY` |
| 8b | `sum(float8)` under parallel aggregation, 12 executions | yes: 10 distinct sums (`1.1295979012344832e+19`, `…4775e+19`, …) | parallel off (1 distinct), or `sum(v::numeric)` |
| 8c | Serial `sum(float8)` before vs after a no-op update of 500 rows | yes: `…3175e+19` vs `…3276e+19` | `sum(v ORDER BY id)` or numeric |
| 8d | JIT forced on vs off | no difference in results | nothing needed for results |
| 8e | `synchronize_seqscans`: `LIMIT 3` while another session is half-way through a scan of the same 71 MB table | yes: `2,3,4` vs `249921,249922,249923` | `synchronize_seqscans = off` |
| 9 | Two sessions inserting concurrently: who gets which serial id | yes: 6 distinct interleavings in 6 runs | one session per database |

Not reproduced as a timing race but implied by 5e and 6: autovacuum and auto-analyze run asynchronously, so on a long-lived test database they can produce those differences on their own **(not measured)**. A glibc or ICU upgrade changing sort order **(background, not measured)**.

Only one Crux column has a clock/random/uuid `DEFAULT`; Rails supplies `created_at`/`updated_at` from the application clock, so freezing application time covers nearly all of it.

## Experiment 3: determinism check harness

`exp3_harness.rb`: clone the 103 MB template, run 40 statements (inserts, updates, deletes, upserts, joins, aggregates, a rolled-back transaction, trigram search, two concurrent writer sessions), record every result set in order, dump all 191 tables sorted plus all sequences, repeat, diff. Three pairs of runs per line; a line is IDENTICAL only if all three pairs match.

| Configuration (both runs from a `FILE_COPY` clone) | Result | Statements differing (of 40) | Tables differing |
|---|---|---|---|
| No mitigations | different | 12: clock 3, random 2, uuid 1, xid 2, unordered 1, float 2, concurrency 1 | climbs, gyms, users |
| No mitigations, results compared as sets | different | 11 | climbs, gyms, users |
| **All mitigations** | **identical** | 0 | none |
| All except clock (bind fixed timestamps) | different | 3 | climbs, users |
| All except seed (`setseed`) | different | 2 | climbs |
| All except uuid (derived ids) | different | 1 | users |
| All except sysattr (don't read `xmin`/`txid_current`) | different | 2 | none |
| All except serial (single writer session) | different | 1 | gyms |
| All except order (`ORDER BY` with unique key) | identical | 0 | none |
| All except parallel (`max_parallel_workers_per_gather = 0`) | identical | 0 | none |
| All except float (numeric sums) | identical | 0 | none |
| Only one mitigation on (each of the eight) | different | 9–11 | climbs, (gyms,) users |

The last three leave-one-out lines are identical because the mitigations overlap: with parallelism off, unordered scans and float sums from two clones are stable; with `ORDER BY` and numeric on, parallelism is harmless. Unordered results differ between clones only when parallel query is on (statement 14).

| Run B's start state produced differently (run A = `FILE_COPY` clone) | All mitigations | All except order |
|---|---|---|
| `WAL_LOG` clone | identical | identical |
| `pg_dump`/`psql` restore + `ANALYZE` | identical | **different**: 2 statements (`GROUP BY` and `DISTINCT` without `ORDER BY`) |
| Reused database, earlier test rolled back | **different**: 9 statements, 5 tables + sequences (all from serial ids) | not run |
| Reused database, rolled back + every sequence `setval` to the template | identical | identical |

Per run on the dev cluster (median): clone 151 ms, workload 757 ms, canonical dump of 191 tables (500k-row sends) 1,668 ms. The dump is the expensive part of checking, not the reset.

## Experiment 4: read/write sets per test

### What Postgres can report (`exp4_probe.rb`, private cluster)

| Source | Granularity | Works inside a never-committed test transaction? | Finding |
|---|---|---|---|
| `pg_stat_xact_user_tables` | table: scans, tuples inserted/updated/deleted | yes | Exact for the 9-statement workload: `climbs(idx=5,ins=1,upd=1) gyms(idx=1,ins=1) sends(idx=4,ins=2,del=1) users(idx=5,ins=1)`. Counts survive `ROLLBACK TO SAVEPOINT`. |
| `pg_stat_user_tables` | same, cumulative | lags | A second session saw nothing right after 3 scans; saw them after 1.3 s plus another statement in the scanning session. Inside a reader transaction the value is cached until `pg_stat_clear_snapshot()`. |
| Sum of the two views | same | yes | Monotonic whatever the flush timing; this is what the RSpec tracker uses. |
| `EXPLAIN (VERBOSE, FORMAT JSON)` | columns per scan node | n/a (per query) | Over-reports: for a query needing `sends.id, user_id, created_at` the seq scan node listed all 10 columns of sends. |
| `auto_explain` (session `LOAD`, plans sent to the client as `LOG`) | relations per executed plan, including nested statements | yes | 3 plans for 2 statements; the foreign-key check on gyms fired by an `INSERT INTO gym_walls` was included. |
| `pg_locks` `SIReadLock` under `SERIALIZABLE` | rows read: relation, page or tuple | yes, but only at that isolation level | Seq scans lock the whole relation (gyms, gym_walls, climb_sessions); an index lookup locked one tuple of sends (`page 0, tuple 5`) plus an index page; a 3-row range locked a heap page. |
| `xmin = txid_current()` | rows written | partly | Found inserts and updates (users 1, sends 1, climbs 1); misses deletes; a row inserted inside a savepoint has the subtransaction's xid (10025 vs 10024) and is missed. |
| Logical decoding (`test_decoding`, needs `wal_level=logical`) | exact row-level writes | **no** | 7 row changes for the committed run; nothing for the rolled-back run. Useless under transactional tests. |
| `pg_stat_statements` (needs preload) | normalised statement text, calls, rows, buffers | yes | 10 entries for 9 statements + `BEGIN`/`ROLLBACK`; no table or column list. |

Pitfalls measured:

- **Stale pending counters.** A new transaction that had run nothing still showed the previous (rolled-back) transaction's counters in `pg_stat_xact_user_tables`; they cleared after more than 1 s idle or after `pg_stat_force_next_flush()`. Reading the xact view alone misattributes work to the next test.
- **Wrong `n_live_tup` after load.** Bulk insert followed at once by `ANALYZE` left `n_live_tup` at 2x the real count (users 4,000 for 2,000 rows) because the insert counters flushed after `ANALYZE`.
- **Foreign keys widen read sets.** `INSERT INTO gym_walls` scans gyms. `DELETE FROM gyms WHERE id = 50` scanned 32 tables (every table referencing gyms).
- **The planner reads data.** `EXPLAIN` alone (no execution) of a join with a range bound registered index scans on climbs (2) and sends (3).
- **Blind spots.** `TRUNCATE` registers no tuple deletes (only scans). `nextval` is invisible. An insert's unique-index check is not counted as a read. `SELECT … WHERE false` / `LIMIT 0` and the never-executed inner side of a join register nothing (correct for a dynamic read set, but not a static one).
- Reading the counters: 1.2 ms (xact view, non-zero rows) to 1.95 ms (clear snapshot + both views over 191 tables).

### Ten Crux spec files (`track_tables.rb`, loaded with `-r`, no spec edits)

After every example (still inside its transaction) the tracker reads cumulative + pending counters and attributes the delta to the spec file; it also pulls table names from the SQL text Rails sent (`sql.active_record`).

| Spec file | Examples | SQL statements | Tables read | Tables written | Touched of 191 | Named in SQL text but never scanned |
|---|---|---|---|---|---|---|
| models/gym_chain_spec.rb | 2 | 19 | 6 | 3 | 6 (3.1%) | 0 |
| models/climb_report_spec.rb | 4 | 61 | 10 | 8 | 12 (6.3%) | 0 |
| models/gym_request_spec.rb | 3 | 18 | 5 | 3 | 6 (3.1%) | 0 |
| models/account_deletion_request_spec.rb | 5 | 21 | 3 | 3 | 3 (1.6%) | 0 |
| models/climb_beta_subscription_spec.rb | 4 | 120 | 11 | 8 | 12 (6.3%) | 0 |
| requests/health_spec.rb | 3 | 20 | 2 | 2 | 2 (1.0%) | 0 |
| requests/climb_page_wall_loading_spec.rb | 2 | 98 | 25 | 7 | 26 (13.6%) | 20 (mostly `team_*`) |
| requests/gym_admin_controller_spec.rb | 3 | 226 | 20 | 12 | 22 (11.5%) | 0 |
| requests/merged_gym_slugs_spec.rb | 4 | 111 | 11 | 6 | 12 (6.3%) | 0 |
| requests/merged_climbs_spec.rb | 6 | 493 | 25 | 13 | 26 (13.6%) | 3 |

- Union over the ten files: 42 of 191 tables. In 8 of 10 files: gyms, gym_walls, users, climb_lists, gym_slug_redirects, webhook_registrations.
- Per example: 0 to 23 tables, median 11; 7 of 36 examples touched no table.
- Every table the counters saw was also named in the SQL text (no counter-only tables). The reverse does not hold: up to 20 tables were named in SQL (subqueries, joins) yet never scanned, so counter-based sets are tighter than SQL-text sets.
- Stable: the per-file sets were identical in a second run with `--order rand:4242`, and for three files run alone.
- Overhead: 0.144–0.154 s over 36 examples (about 4 ms each). Wall time "Finished in" 1.56–2.0 s without, 1.92–2.29 s with (3 runs each).
- Full table lists per file: `results/exp4_specs.txt`; raw counters: `results/track_run1.json`.

What this says about a schema/data dependency: at table granularity a spec depends on 1–14% of tables, so a data or migration change to one table would select a small share of these specs, except for the six hub tables above, which nearly every spec that builds a gym or a user touches. Column granularity is not available from Postgres without over-reporting.

## Background: databases designed to be deterministic or value-like (not measured)

- **Datomic**: the database is an immutable value; queries run against a point-in-time value, `with` gives speculative writes without committing.
- **SQLite in-memory**: single process, single writer; snapshot and restore with the backup API or `serialize`/`deserialize`, no server clock or concurrency unless the query asks.
- **FoundationDB**: built on a deterministic simulator (single-threaded, seeded scheduling, simulated network, disk and clock) so any failing run replays exactly.
- **TigerBeetle**: deterministic state machine with a seeded simulator (VOPR); the same inputs give byte-identical state on every replica.
- **Dolt**: SQL database with Git semantics; every commit is a content-addressed value, so branch, diff and reset to a hash are built in.
- **DuckDB**: in-process and embeddable, cheap to recreate from a file; multi-threaded execution can still reorder unordered results (`preserve_insertion_order` and thread settings govern this).
- **PGlite**: Postgres compiled to WASM, single connection, in-memory or file-backed; a data-directory dump gives a restorable snapshot per test.

## Reproduction

From the repo root. Scratch databases are all named `hermetic_*`.

```bash
bin/docker-dev experiments/exact-tests/postgres/01_setup_template.sh                 # templates from postgres_test
bin/docker-dev bundle exec ruby experiments/exact-tests/postgres/exp1_reset.rb       # exp 1 (a)(b)(c) + identity
bin/docker-dev experiments/exact-tests/postgres/exp1b_restore_and_physical.sh        # exp 1 (d) + file-level identity
bin/docker-dev bash -c 'experiments/exact-tests/postgres/private_cluster.sh start && PGPORT=5544 LABEL=fsync_on bundle exec ruby experiments/exact-tests/postgres/exp1_reset.rb'   # fsync=on
bin/docker-dev bundle exec ruby experiments/exact-tests/postgres/exp2_violations.rb  # exp 2
bin/docker-dev bundle exec ruby experiments/exact-tests/postgres/exp3_harness.rb     # exp 3 (about 3 min)
bin/docker-dev bash -c 'PGPORT=5544 bundle exec ruby experiments/exact-tests/postgres/exp4_probe.rb'   # exp 4a
bin/docker-rspec -r ./experiments/exact-tests/postgres/track_tables.rb $(cat experiments/exact-tests/postgres/exp4_spec_list.txt)   # exp 4b
bin/docker-dev ruby experiments/exact-tests/postgres/exp4_summarise.rb               # table from results/track.json
bin/docker-dev experiments/exact-tests/postgres/cleanup.sh                           # drop hermetic_* + private cluster
# or everything except 4b in one go:
bin/docker-dev experiments/exact-tests/postgres/run_all.sh
```

`rails db:schema:load` timing: `RAILS_ENV=test DATABASE_URL=postgres://rails:password@127.0.0.1:5432/hermetic_rails bin/rails db:schema:load` inside `bin/docker-dev`, after `CREATE DATABASE hermetic_rails TEMPLATE template0`.

## What could not be done or was not measured

- **Production-like storage.** All numbers are from one 4-core cloud container on an overlay disk; PostgreSQL 15, not production's 17. Schema-load timings (d) were not repeated with `fsync=on`.
- **Autovacuum and auto-analyze as a live race.** Shown only by running `VACUUM`/`ANALYZE` explicitly at the point autovacuum could fire.
- **Collation version drift** (glibc/ICU upgrade) and cross-machine float differences: not testable on one image.
- **Column-level and row-level read sets for the Crux specs.** Only table level was collected; the column and row probes were done on hand-written queries.
- **Whole-suite tracking.** Ten spec files only (the full suite was out of scope); sets for specs using `before_all`, threads or a second connection were not examined. Another backend's unflushed counters would be attributed late.
- **`pg_stat_statements` / logical decoding on the shared dev cluster**: they need a restart (`shared_preload_libraries`, `wal_level`), so they ran only on the private cluster.
- **Copy-on-write clones** (filesystem reflinks, PG 18 `file_copy_method = clone`) and running the cluster on tmpfs: not available or not tried here.
- **Byte identity after `TRUNCATE`/`DELETE` resets**: not checked (logical identity only).

## Housekeeping

- All `hermetic_*` databases and the private cluster were dropped; `postgres_test*` were only read (and used normally by `bin/docker-rspec`).
- Large regenerable dumps now go to `experiments/exact-tests/postgres/dumps/` (ignored by a `.gitignore` inside that folder).
- Commit `40a170a` ("Add exact test selection prototype and experiments", made by another session while this work was running) picked up early copies of six dump files from `results/` (`schema.sql`, `schema.dump`, `tpl_empty.sql`, `tpl_empty.dump`, `tpl_seed.sql`, `tpl_seed.dump`, about 9.6 MB, 118k lines). They have since been deleted from the working tree and are not needed; nothing was committed from this work.
