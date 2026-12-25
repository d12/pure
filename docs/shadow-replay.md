# Holding a port to real traffic

Specs exercise fictional rows; production has long names, odd time zones and rows written by code that no longer exists. This runs the requests production really got through the old Rails app and the Pure port, offline, on one private copy of the database, and says where they differ. It is layer 6 of `docs/porting-equivalence.md`.

## The method

A recorded production response is only an oracle for the database it was given on, which is gone by the time anyone replays it. So production is asked for two things only, its **requests** and one **copy of its database**, and the old app answers the requests again on that copy:

1. **Requests** (`tools/railslog.py`): read from the log the Rails app already writes. A Lograge line with the user's id and the parameters is a whole request, so nothing is added to the app and nothing is deployed. What the log lost (a filtered parameter, a list or an object cut short) is counted by reason and left out, never guessed. A repeat of the same request is run once and counted.
2. **The old app's answer** (`tools/railsshadow.rb`): each request runs in Rails on the copy, in one transaction that is rolled back. Triggers note the rows it changed, and they are read back as `COPY` lines before the rollback, so a request costs the same on a large database.
3. **The port's answer** (`tools/shadow.py`): the same copy, loaded with the port's row functions. `pure query` runs the request through the port's adapter (`replay.tx`, a `replay.req` to an `http.tx`) and never writes.
4. **Compared**: status, Location, body, and writes. Rails' changed rows are put into the port's database by its own loaders, and the keys and values that then differ from the copy (`pure query --changes`) must be the ones the port changes. A write to a table nobody thought of shows, in either direction.

Every request starts from the same state, so the order does not matter, one difference cannot cause the next, and any request can be run again alone (`--only ID`). Take the log from the hours **before** the copy: the rows it names are then there. A request whose status on the copy is not one production gave is marked *drifted* (what it did had already been done, or the row had gone); it is still compared, since both sides see the same rows.

## Safety

- **The run cannot touch production.** The runner refuses a database without the table `pure_shadow_copy`, which only whoever makes the copy creates; it refuses a Redis that is not loopback, every outgoing connection except the database, and keeps jobs and mail in memory. Run it without any service's key and in a network with no way out as well: a C library could connect without Ruby's sockets.
- **The data stays where it is.** Copies, traces and the Pure database hold real data and belong on a machine made for the run and deleted after it. The report holds none: routes, JSON paths, columns, types, lengths and request ids. A JSON key prints only if it is a word of the two programs' sources, since a key can be data. `--values` prints values, for looking into one request on that machine.

## Reading the report

List items with an `id` are compared with their own counterpart, so "the same 40 items in another order" is one difference and not one per field; two texts say how they differ when that gives nothing away (only spaces or case, times under a second apart, JSON whose differing path follows). Two orders to suspect first: the old app's query has no `ORDER BY` (any order is right), or it orders by text and the copy's database has a language's collation where the port compares bytes. RDS PostgreSQL's en_US.UTF-8 is `lib/collate.pure`; a development database is often C, which hides the difference until real data shows it.

## What it does not show

- Requests the log cannot rebuild: uploads, filtered text, long parameters; and headers and cookies it does not hold (language, idempotency keys, API keys).
- Calls to outside services: both sides are refused, and `refused_calls` counts Rails'. Specs cover those (`tools/railsrecord.rb`).
- Jobs (counted by class in the traces, not compared), time spent, and concurrency.

## Measured

Sandbox Xeon, Crux's Rails app in its production environment, the port at `crux-app-pure` 297be92, 1,234 requests made as many users over its API and committed, with their real log as the input:

| | 18,000 rows | 503,000 sends, 44,000 climbs, 9,700 users |
|---|---|---|
| Distinct requests | 1,171 | 1,171 |
| Rails | 33.2 s | 46.5 s |
| Pure, 4 consoles | 7.1 s | 39.9 s |
| Same answer and writes | 749 | 749 |

137 of 216 routes agreed on every request. Among the differences are faults in ported routes, such as a send logged on a competition climb (Rails 422, Pure 200) and `fist_bumps.climb_comment_id` set where Rails leaves it NULL. The comparison was checked by changing the oracle: a changed cell, a write left out, a write added and a delete left out were each reported, and nothing else was. The copy's rows were the same after the run (checksums of six tables), and none of 626 names, addresses, slugs and comment texts of the database occurs in the report.

## Running it

```
psql "$COPY" -c 'create table pure_shadow_copy()'                       # in the copy, by hand
python3 -I tools/railslog.py web.log --routes ' /api/' --per-action 200 > requests.jsonl
python3 tools/railsschema.py APP/db/schema.rb -o full                    # every table, for the traces
DATABASE_URL=$COPY SHADOW_IN=requests.jsonl SHADOW_OUT=traces.jsonl SHADOW_SQL=full.sh bin/rails runner tools/railsshadow.rb
python3 tools/shadow.py --load COPIES --db db --sql schema.sh --app replay.pure      # COPIES: what schema.sh exports, TABLE.copy
python3 tools/shadow.py --db db --sql schema.sh --trace-sql full.sh --app replay.pure traces.jsonl > report.txt
```

`crux-app-pure/shadow.sh` is all of it for Crux. `python3 tests/shadow.py` checks the log reader and `--changes`.
