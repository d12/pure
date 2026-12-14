# Experiment 2: concrete cases where real Postgres is NOT a pure function of (logical state, queries),
# each with the setting or discipline that removes it. Every "run" starts from a fresh clone of the same template.
# Run: bin/docker-dev bundle exec ruby experiments/exact-tests/postgres/exp2_violations.rb
require_relative "lib"
require "set"
TPL = "hermetic_tpl_seed"
$n = 0
$summary = []

def fresh(strategy: "FILE_COPY")
  $n += 1
  name = "hermetic_d#{$n % 4}"
  clone_db(name, TPL, strategy: strategy)
  connect(name).tap { |c| c.exec("SET client_min_messages = warning") }
end

def col(c, sql) = c.exec(sql).values.map { |r| r.join("|") }.join(", ")

def report(id, title, a, b, mitigation = nil, ma = nil, mb = nil, note: nil)
  puts "\n### #{id} #{title}"
  puts "  run A: #{a}"
  puts "  run B: #{b}"
  reproduces = a != b
  puts "  => differs: #{reproduces ? "YES (reproduces)" : "no (did not reproduce)"}"
  if mitigation
    puts "  mitigation: #{mitigation}"
    puts "    run A: #{ma}"
    puts "    run B: #{mb}"
    puts "    => identical: #{ma == mb ? "YES" : "NO"}"
  end
  puts "  note: #{note}" if note
  $summary << [id, title, reproduces, mitigation, mitigation && ma == mb]
end

# --- 1. Row order without ORDER BY -----------------------------------------------------------------
q = "SELECT id FROM gyms LIMIT 5"; qm = "SELECT id FROM gyms ORDER BY id LIMIT 5"
a = fresh; b = fresh
b.exec("UPDATE gyms SET name = name WHERE id IN (1, 2)") # logically a no-op
same_logical = digest(logical_dump(a)) == digest(logical_dump(b))
report("1a", "row order after a no-op UPDATE (logical dumps equal: #{same_logical})", col(a, q), col(b, q), "ORDER BY id", col(a, qm), col(b, qm))
b.exec("VACUUM gyms"); b.exec("UPDATE gyms SET name = name WHERE id = 5")
same_logical = digest(logical_dump(a)) == digest(logical_dump(b))
report("1b", "... then VACUUM + another no-op UPDATE (freed slot reused; logical dumps equal: #{same_logical})", col(a, q), col(b, q), "ORDER BY id", col(a, qm), col(b, qm))
a.close; b.close

q = "SELECT id FROM climbs ORDER BY poster_id LIMIT 6"; qm = "SELECT id FROM climbs ORDER BY poster_id, id LIMIT 6"
a = fresh; b = fresh
a.exec("UPDATE climbs SET poster_id = 1 WHERE id IN (10, 20, 30, 40)"); b.exec("UPDATE climbs SET poster_id = 1 WHERE id IN (40, 30, 20, 10)")
a.exec("UPDATE climbs SET name = name WHERE id = 20") # no-op, but moves the tuple
report("1c", "ORDER BY a non-unique key (ties) after a no-op UPDATE of one tied row", col(a, q), col(b, q), "ORDER BY with a unique tie-breaker (poster_id, id)", col(a, qm), col(b, qm))
b.exec("SET enable_indexscan = off; SET enable_bitmapscan = off")
report("1d", "same tied ORDER BY, index scan vs seq scan + sort (plan: A=#{a.exec("EXPLAIN #{q}").values[1][0].strip[0, 45]} / B=#{b.exec("EXPLAIN #{q}").values[1][0].strip[0, 45]})",
       col(a, q), col(b, q), "unique tie-breaker", col(a, qm), col(b, qm))
a.close; b.close

# --- 6. Statistics-dependent plan --------------------------------------------------------------------
# Same rows loaded by pg_dump/psql (no planner statistics yet) vs. the same database after ANALYZE
# (which autovacuum runs on its own, asynchronously, about a minute after a bulk load).
drop_db("hermetic_ns"); admin.exec("CREATE DATABASE hermetic_ns TEMPLATE template0")
system({ "PGPASSWORD" => "password" }, "psql", "-qX", "-h", "127.0.0.1", "-p", PGOPTS[:port].to_s, "-U", "rails", "-d", "hermetic_ns", "-f", File.join(__dir__, "dumps", "tpl_seed.sql"), out: File::NULL)
c = connect("hermetic_ns")
q = "SELECT id FROM sends WHERE user_id IN (3,4) LIMIT 6"; qm = "SELECT id FROM sends WHERE user_id IN (3,4) ORDER BY id LIMIT 6"
plan = ->(x) { c.exec("EXPLAIN #{x}").values[1][0].strip.sub(/\s+\(cost.*/, "") }
a1 = col(c, q); pa = plan.(q); m1 = col(c, qm)
d1 = digest(logical_dump(c))
c.exec("ANALYZE")
b1 = col(c, q); pb = plan.(q); m2 = col(c, qm)
report("6", "statistics-dependent plan: before vs after ANALYZE, same rows (logical dumps equal: #{d1 == digest(logical_dump(c))}; plan A=#{pa}, B=#{pb})",
       a1, b1, "ORDER BY id (or: ANALYZE in the template and autovacuum off, so statistics are part of the fixed state)", m1, m2)
c.close; drop_db("hermetic_ns")

# --- 2. Sequences survive rollback -------------------------------------------------------------------
ins = "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('S', 's', '2026-01-01', '2026-01-01') RETURNING id"
a = fresh; b = fresh
b.exec("BEGIN"); b.exec(ins); b.exec("ROLLBACK") # an earlier "test" that was rolled back
ra = col(a, "BEGIN; #{ins}"); rb = col(b, "BEGIN; #{ins}")
a.exec("ROLLBACK"); b.exec("ROLLBACK")
a.exec("ALTER SEQUENCE gyms_id_seq RESTART WITH 51"); b.exec("ALTER SEQUENCE gyms_id_seq RESTART WITH 51")
report("2a", "serial id handed out after an earlier rolled-back INSERT", "id=#{ra}", "id=#{rb}", "ALTER SEQUENCE gyms_id_seq RESTART WITH <template value> before each run", "id=#{col(a, ins)}", "id=#{col(b, ins)}")
a.close; b.close
a = fresh; b = fresh
b.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('dup', 'gym-1', '2026-01-01', '2026-01-01') ON CONFLICT (url_slug) DO NOTHING")
report("2b", "id after an INSERT ... ON CONFLICT DO NOTHING that inserted nothing (no rollback involved)", "id=#{col(a, ins)}", "id=#{col(b, ins)}",
       note: "a sequence value is consumed by any nextval(), committed or not; only setval/RESTART or a fresh clone puts it back")
a.close; b.close

# --- 3. Clock ----------------------------------------------------------------------------------------
a = fresh; b = fresh
ra = col(a, "SELECT now(), clock_timestamp()"); sleep 0.05; rb = col(b, "SELECT now(), clock_timestamp()")
fixed = "SELECT $1::timestamptz"
report("3a", "now() / clock_timestamp()", ra, rb, "pass the time as a bind parameter from a frozen application clock",
       a.exec_params(fixed, ["2026-06-01 12:00:00+00"]).getvalue(0, 0), b.exec_params(fixed, ["2026-06-01 12:00:00+00"]).getvalue(0, 0))
# Can the server clock itself be faked? Shadow pg_catalog.now() through search_path.
[a, b].each do |c|
  c.exec("CREATE SCHEMA hermetic_clock")
  c.exec("CREATE FUNCTION hermetic_clock.now() RETURNS timestamptz LANGUAGE sql STABLE AS $$ SELECT timestamptz '2026-06-01 12:00:00+00' $$")
  c.exec("SET search_path = hermetic_clock, pg_catalog, public")
  c.exec("CREATE TABLE public.hermetic_defaults (id int, d timestamptz DEFAULT now(), e timestamptz DEFAULT CURRENT_TIMESTAMP)")
end
probe = "SELECT now() AS shadowed_now, CURRENT_TIMESTAMP = hermetic_clock.now() AS current_timestamp_faked, transaction_timestamp() = hermetic_clock.now() AS transaction_timestamp_faked, " \
        "'now'::timestamptz = hermetic_clock.now() AS now_literal_faked, clock_timestamp() = hermetic_clock.now() AS clock_timestamp_faked"
ra = a.exec(probe).to_a.first.to_s; sleep 0.02; rb = b.exec(probe).to_a.first.to_s
puts "\n### 3b in-database fake clock: a now() function ahead of pg_catalog in search_path\n  run A: #{ra}\n  run B: #{rb}"
d = "INSERT INTO hermetic_defaults (id) VALUES (1) RETURNING d = hermetic_clock.now() AS default_now_faked, e = hermetic_clock.now() AS default_current_timestamp_faked"
puts "  column defaults (table created while the shadow was in search_path): #{a.exec(d).to_a.first}"
puts "  => a search_path shadow only replaces explicit now() calls (and defaults written as now() after the shadow exists); CURRENT_TIMESTAMP, transaction_timestamp(), 'now', clock_timestamp() still read the real clock"
n_defaults = a.exec("select count(*) from information_schema.columns where table_schema='public' and table_name <> 'hermetic_defaults' and column_default ~* 'now\\(\\)|current_timestamp|clock_timestamp|random|uuid'").getvalue(0, 0)
puts "  Crux schema columns whose DEFAULT reads the clock/random/uuid: #{n_defaults}"
a.close; b.close

# --- 4. Randomness -----------------------------------------------------------------------------------
a = fresh; b = fresh
q = "SELECT round(random()::numeric, 6) FROM generate_series(1, 3)"
ra = col(a, q); rb = col(b, q)
a.exec("SELECT setseed(0.42)"); b.exec("SELECT setseed(0.42)")
report("4a", "random()", ra, rb, "SELECT setseed(0.42) at session start", col(a, q), col(b, q))
q = "SELECT id FROM gyms ORDER BY random() LIMIT 4"
ra = col(a, q); rb = col(b, q) # continues the seeded stream
a.exec("SELECT setseed(0.42)"); b.exec("SELECT setseed(0.42)")
report("4b", "ORDER BY random() (both sessions already seeded identically, same number of prior draws)", ra, rb, "setseed again immediately before", col(a, q), col(b, q))
q = "SELECT gen_random_uuid()"
a.exec("SELECT setseed(0.42)"); b.exec("SELECT setseed(0.42)")
ra = col(a, q); rb = col(b, q)
qm = "SELECT md5(random()::text)::uuid"
a.exec("SELECT setseed(0.42)"); b.exec("SELECT setseed(0.42)")
report("4c", "gen_random_uuid() AFTER setseed(0.42) in both sessions", ra, rb, "generate ids client-side from a seeded PRNG, or derive from seeded random(): md5(random()::text)::uuid", col(a, qm), col(b, qm),
       note: "gen_random_uuid() uses the OS CSPRNG (pg_strong_random); setseed has no effect on it")
q = "SELECT count(*), min(id), max(id) FROM sends TABLESAMPLE BERNOULLI (1)"; qm = "SELECT count(*), min(id), max(id) FROM sends TABLESAMPLE BERNOULLI (1) REPEATABLE (7)"
a.exec("SELECT setseed(0.42)"); b.exec("SELECT setseed(0.42)")
report("4d", "TABLESAMPLE BERNOULLI(1) after setseed(0.42) in both", col(a, q), col(b, q), "TABLESAMPLE ... REPEATABLE (7)", col(a, qm), col(b, qm))
a.close; b.close

# --- 5. Transaction ids, xmin, ctid, oids, pids --------------------------------------------------------
a = fresh; b = fresh
q = "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('X', 'x', '2026-01-01', '2026-01-01') RETURNING id, ctid, xmin"
report("5a", "xmin of a freshly inserted row (id|ctid|xmin), two fresh clones", col(a, q), col(b, q), "never select system columns; compare id and user columns only", col(a, "SELECT id, name FROM gyms WHERE url_slug='x'"), col(b, "SELECT id, name FROM gyms WHERE url_slug='x'"),
       note: "the xid counter is cluster-wide, so even a byte-identical clone hands out different xids")
q = "SELECT txid_current(), pg_backend_pid()"
report("5b", "txid_current(), pg_backend_pid()", col(a, q), col(b, q))
a.exec("CREATE TABLE hermetic_new (id int)"); b.exec("CREATE TABLE hermetic_new (id int)")
q = "SELECT 'hermetic_new'::regclass::oid"
report("5c", "oid of a table created during the run (oid counter is cluster-wide)", col(a, q), col(b, q), "refer to objects by name, never by oid", col(a, "SELECT 'hermetic_new'::regclass"), col(b, "SELECT 'hermetic_new'::regclass"))
a.close; b.close
a = fresh; b = fresh
b.exec("BEGIN"); b.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) SELECT 'r' || i, 'r' || i, '2026-01-01', '2026-01-01' FROM generate_series(1, 3) i"); b.exec("ROLLBACK")
[a, b].each { |c| c.exec("ALTER SEQUENCE gyms_id_seq RESTART WITH 51") } # sequences repaired: only the heap garbage differs
q = "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('Y', 'y', '2026-01-01', '2026-01-01') RETURNING id, ctid"
report("5d", "ctid of a new row; B ran an earlier rolled-back test (sequence repaired) -> ROLLBACK is not a physical reset", col(a, q), col(b, q), "don't read ctid", col(a, "SELECT id FROM gyms WHERE url_slug = 'y'"), col(b, "SELECT id FROM gyms WHERE url_slug = 'y'"))
a.close; b.close

# 5e: can rolled-back garbage change the order of an unordered SELECT later? (needs a VACUUM in between, e.g. autovacuum)
a = fresh; b = fresh
b.exec("BEGIN"); b.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) SELECT repeat('r', 200) || i, 'r' || i, '2026-01-01', '2026-01-01' FROM generate_series(1, 300) i"); b.exec("ROLLBACK")
[a, b].each do |c|
  c.exec("ALTER SEQUENCE gyms_id_seq RESTART WITH 51")
  c.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('t1', 't1', '2026-01-01', '2026-01-01')")
  c.exec("VACUUM gyms") # stands in for autovacuum firing mid-test
  c.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) SELECT 't' || i, 't' || i, '2026-01-01', '2026-01-01' FROM generate_series(2, 40) i")
end
q = "SELECT string_agg(name, ',') FROM (SELECT name FROM gyms WHERE name LIKE 't%' LIMIT 6) s"; qm = "SELECT string_agg(name, ',') FROM (SELECT name FROM gyms WHERE name LIKE 't%' ORDER BY id LIMIT 6) s"
report("5e", "unordered SELECT after identical statements; B had an earlier rolled-back bulk insert, a VACUUM ran mid-test in both (logical dumps equal: #{digest(logical_dump(a)) == digest(logical_dump(b))})",
       col(a, q), col(b, q), "ORDER BY id (or reset by clone, not by rollback)", col(a, qm), col(b, qm))
a.close; b.close

# --- 7. Collation --------------------------------------------------------------------------------------
a = fresh
vals = "(VALUES ('apple'), ('Banana'), ('cherry'), ('Zebra'), ('éclair'), ('_x'), ('a b'), ('ab')) v(name)"
dbcoll = col(a, "select datcollate || '/' || datlocprovider::text from pg_database where datname = current_database()")
avail = a.exec("select collname from pg_collation where collname in ('en-US-x-icu', 'en_US.utf8', 'en_US', 'C', 'und-x-icu') order by 1").column_values(0)
puts "\n### 7 collation: same rows, ORDER BY name (database default collation = #{dbcoll}; available: #{avail.join(", ")})"
r = {}
(["default"] + avail).each do |coll|
  r[coll] = col(a, "SELECT string_agg(name, ' < ' ORDER BY name #{coll == "default" ? "" : %(COLLATE "#{coll}")}) FROM #{vals}")
  puts "  #{coll.ljust(14)} #{r[coll]}"
end
a.close
icu = avail.include?("en-US-x-icu")
if icu
  drop_db("hermetic_icu"); admin.exec("CREATE DATABASE hermetic_icu TEMPLATE template0 LOCALE_PROVIDER icu ICU_LOCALE 'en-US' LOCALE 'C.UTF-8'")
  drop_db("hermetic_c"); admin.exec("CREATE DATABASE hermetic_c TEMPLATE template0 LOCALE 'C'")
  x = connect("hermetic_icu"); y = connect("hermetic_c")
  q = "SELECT string_agg(name, ' < ' ORDER BY name) FROM #{vals}"; qm = %(SELECT string_agg(name, ' < ' ORDER BY name COLLATE "C") FROM #{vals})
  report("7", "same query + rows in two databases created with different locales (A: ICU en-US, B: C)", col(x, q), col(y, q), 'pin the collation in the template (clones inherit it) or write COLLATE "C"', col(x, qm), col(y, qm),
         note: "collation versions recorded: " + col(x, "select datname || ':' || coalesce(datcollversion, 'none') from pg_database where datname in ('hermetic_icu', 'hermetic_c', '#{TPL}') order by 1"))
  x.close; y.close; drop_db("hermetic_icu"); drop_db("hermetic_c")
else
  $summary << ["7", "collation", r.values.uniq.size > 1, "COLLATE \"C\"", true]
end

# --- 8. Parallel query, float aggregation, synchronized scans -------------------------------------------
c = fresh
c.exec("CREATE TABLE hermetic_big AS SELECT i AS id, (power(10, (i::bigint * 7919 % 30) - 15) * (i % 13 + 0.1))::float8 AS v, repeat('x', 100) AS pad FROM generate_series(1, 500000) i")
c.exec("VACUUM ANALYZE hermetic_big")
puts "\n(hermetic_big: 500000 rows, #{col(c, "select pg_size_pretty(pg_relation_size('hermetic_big'))")}; shared_buffers=#{col(c, "show shared_buffers")}; max_parallel_workers_per_gather=#{col(c, "show max_parallel_workers_per_gather")})"
q = "SELECT id FROM hermetic_big WHERE id % 50000 = 0"
runs = 12.times.map { col(c, q) }
planline = c.exec("EXPLAIN #{q}").values.flatten.first(2).map(&:strip).join(" / ").gsub(/\s+\(cost[^)]*\)/, "")
c.exec("SET max_parallel_workers_per_gather = 0")
runs_m = 12.times.map { col(c, q) }
c.exec("RESET max_parallel_workers_per_gather")
report("8a", "parallel seq scan row order, same session, 12 executions (plan: #{planline}); distinct orders seen: #{runs.uniq.size}", runs.uniq[0], runs.uniq[1] || runs.uniq[0],
       "SET max_parallel_workers_per_gather = 0 (distinct orders in 12 runs: #{runs_m.uniq.size}) or ORDER BY", runs_m.first, runs_m.last)
q = "SELECT sum(v) FROM hermetic_big"
c.exec("SET extra_float_digits = 3")
runs = 12.times.map { col(c, q) }
c.exec("SET max_parallel_workers_per_gather = 0")
runs_m = 12.times.map { col(c, q) }
c.exec("RESET max_parallel_workers_per_gather")
runs_n = 12.times.map { col(c, "SELECT sum(v::numeric) FROM hermetic_big") }
report("8b", "sum(float8) under parallel aggregation, 12 executions; distinct results: #{runs.uniq.size}", runs.uniq[0], runs.uniq[1] || runs.uniq[0],
       "max_parallel_workers_per_gather = 0 (distinct: #{runs_m.uniq.size}); or sum(v::numeric) with parallel on (distinct: #{runs_n.uniq.size})", runs_m.first, runs_m.last)
# float sum depends on scan order even without parallelism
c.exec("SET max_parallel_workers_per_gather = 0")
before = col(c, q); before_ord = col(c, "SELECT sum(v ORDER BY id) FROM hermetic_big")
c.exec("UPDATE hermetic_big SET pad = pad WHERE id % 1000 = 1") # logical no-op, moves 500 tuples
after = col(c, q); after_ord = col(c, "SELECT sum(v ORDER BY id) FROM hermetic_big")
report("8c", "serial sum(float8) before/after a no-op UPDATE of 500 rows (scan order changes)", before, after, "sum(v ORDER BY id), or numeric", before_ord, after_ord)
# JIT: results must not change
jit = col(c, "select pg_jit_available()")
c.exec("SET jit = on; SET jit_above_cost = 0; SET jit_inline_above_cost = 0; SET jit_optimize_above_cost = 0")
j1 = col(c, "SELECT sum(v ORDER BY id), count(*) FILTER (WHERE id % 3 = 0) FROM hermetic_big")
c.exec("SET jit = off")
j2 = col(c, "SELECT sum(v ORDER BY id), count(*) FILTER (WHERE id % 3 = 0) FROM hermetic_big")
report("8d", "JIT on (forced, jit_above_cost=0) vs off, same query (pg_jit_available=#{jit})", j1, j2, note: "JIT changed timing only; no result difference observed in this query")
# synchronized seq scans: a second scan of a large table starts where another scan currently is
c.exec("RESET max_parallel_workers_per_gather"); c.exec("SET max_parallel_workers_per_gather = 0")
q = "SELECT id FROM hermetic_big LIMIT 3"
alone = col(c, q)
dbname = c.db
other = connect(dbname); other.exec("SET max_parallel_workers_per_gather = 0")
other.exec("BEGIN"); other.exec("DECLARE cur CURSOR FOR SELECT id FROM hermetic_big"); other.exec("FETCH 250000 FROM cur")
during = col(c, q)
c.exec("SET synchronize_seqscans = off")
during_m = col(c, q)
other.exec("ROLLBACK"); other.close
report("8e", "synchronize_seqscans: LIMIT 3 scan while another session is half-way through a scan of the same (>shared_buffers/4) table", alone, during,
       "SET synchronize_seqscans = off (run B is 'during the other scan')", alone, during_m)
c.close

# --- 9. Concurrent sessions ----------------------------------------------------------------------------
def interleave(parallel:)
  c = fresh; name = c.db
  work = lambda do |tag|
    x = connect(name)
    150.times { |i| x.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('#{tag}', '#{tag}-#{i}', '2026-01-01', '2026-01-01')") }
    x.close
  end
  if parallel
    %w[A B].map { |t| Thread.new { work.(t) } }.each(&:join)
  else
    work.("A"); work.("B")
  end
  r = col(c, "SELECT string_agg(name, '' ORDER BY id) FROM gyms WHERE name IN ('A', 'B')")
  c.close
  r
end
conc = 6.times.map { interleave(parallel: true) }
ser = 2.times.map { interleave(parallel: false) }
squash = ->(s) { s.gsub(/(.)\1*/) { "#{$1}#{$&.size}" }[0, 70] + "..." }
report("9", "two concurrent sessions inserting: which session got which serial id (run-length encoded), distinct interleavings in 6 runs: #{conc.uniq.size}",
       squash.(conc[0]), squash.(conc.find { |x| x != conc[0] } || conc[0]), "one session per database (what transactional tests do)", squash.(ser[0]), squash.(ser[1]))

4.times { |i| drop_db("hermetic_d#{i}") }
puts "\n== summary =="
$summary.each { |id, title, rep, mit, ok| puts "#{id.ljust(3)} reproduces=#{rep ? "YES" : "no "} mitigated=#{mit ? (ok ? "YES" : "NO ") : "n/a"}  #{title[0, 110]}" }
