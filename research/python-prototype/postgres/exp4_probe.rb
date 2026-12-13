# Experiment 4a: what can Postgres itself report about the tables/columns/rows a workload read and wrote?
# Run against the private cluster (pg_stat_statements + auto_explain preloaded, wal_level=logical):
#   bin/docker-dev bash -c 'experiments/exact-tests/postgres/private_cluster.sh start && PGPORT=5544 bundle exec ruby experiments/exact-tests/postgres/exp4_probe.rb'
require_relative "lib"
TPL = "hermetic_tpl_seed"
XACT = <<~SQL
  select relname, seq_scan, idx_scan, n_tup_ins i, n_tup_upd u, n_tup_del d
  from pg_stat_xact_user_tables
  where coalesce(seq_scan,0)+coalesce(idx_scan,0)+n_tup_ins+n_tup_upd+n_tup_del > 0 order by 1
SQL
def fmt(c, sql = XACT) = c.exec(sql).map { |r| "#{r["relname"]}(seq=#{r["seq_scan"]},idx=#{r["idx_scan"]},ins=#{r["i"]},upd=#{r["u"]},del=#{r["d"]})" }.join(" ")
def fresh
  clone_db("hermetic_q", TPL)
  connect("hermetic_q").tap { |c| c.exec("SET client_min_messages = warning") }
end
def section(t) = puts("\n### #{t}")

section "P1 pg_stat_xact_user_tables inside the transaction, after the 9-statement small workload (before ROLLBACK)"
c = fresh
c.exec("BEGIN"); run_small(c)
puts "  #{fmt(c)}"
c.exec("ROLLBACK")
c.exec("BEGIN"); puts "  next transaction, nothing run yet: [#{fmt(c)}]   <- P3: counters of the previous (rolled back) transaction still pending in this backend"
c.exec("ROLLBACK")
sleep 1.2
c.exec("BEGIN"); c.exec("SELECT 1"); c.exec("COMMIT") # an idle point more than 1s after the last flush lets the backend flush
c.exec("BEGIN"); puts "  after >1s idle + one more transaction:  [#{fmt(c)}]"
c.exec("ROLLBACK")
c.exec("BEGIN"); run_small(c); c.exec("SELECT pg_stat_force_next_flush()"); c.exec("ROLLBACK")
c.exec("BEGIN"); puts "  with pg_stat_force_next_flush() before the previous ROLLBACK: [#{fmt(c)}]"
c.exec("ROLLBACK")

section "P2 savepoints: do counters of a rolled-back subtransaction stay?"
c.exec("SELECT pg_stat_force_next_flush()"); c.exec("BEGIN"); c.exec("SAVEPOINT s")
c.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('sp', 'sp', '2026-01-01', '2026-01-01')")
c.exec("SELECT count(*) FROM gym_walls")
c.exec("ROLLBACK TO SAVEPOINT s")
puts "  after ROLLBACK TO SAVEPOINT: #{fmt(c)}"
c.exec("ROLLBACK")

section "P4 cumulative view (pg_stat_user_tables) lag, seen from a second session"
c.exec("SELECT pg_stat_force_next_flush()"); c.exec("SELECT 1")
o = connect("hermetic_q")
cum = ->(x) { x.exec("select seq_scan from pg_stat_user_tables where relname = 'gym_walls'").getvalue(0, 0) }
before = cum.(o)
c.exec("SELECT count(*) FROM gym_walls")
puts "  gym_walls.seq_scan before=#{before}  right after the other session's autocommit SELECT=#{cum.(o)}"
c.exec("SELECT count(*) FROM gym_walls"); c.exec("SELECT count(*) FROM gym_walls")
puts "  after 2 more scans, immediately=#{cum.(o)}"
sleep 1.3; c.exec("SELECT 1")
puts "  after 1.3s + the scanning session ran another statement=#{cum.(o)}"
o.exec("BEGIN"); x1 = cum.(o); c.exec("SELECT count(*) FROM gym_walls"); c.exec("SELECT pg_stat_force_next_flush()"); c.exec("SELECT 1")
x2 = cum.(o); o.exec("SELECT pg_stat_clear_snapshot()"); x3 = cum.(o); o.exec("COMMIT")
puts "  reader inside one transaction (stats_fetch_consistency=#{o.exec("show stats_fetch_consistency").getvalue(0, 0)}): first read=#{x1}, after another flushed scan=#{x2} (cached), after pg_stat_clear_snapshot()=#{x3}"
o.close

section "P5 what the counters do and don't see (each line: statement -> pg_stat_xact_user_tables delta in a fresh transaction)"
probe = lambda do |label, *sqls|
  c.exec("SELECT pg_stat_force_next_flush()"); c.exec("SELECT 1"); c.exec("BEGIN")
  sqls.each { |s| c.exec(s) }
  out = fmt(c)
  out = "#{out.split(" ").size} tables: " + out[0, 260] + " ..." if out.size > 400
  puts "  #{label.ljust(70)} -> [#{out}]"
  c.exec("SELECT pg_stat_force_next_flush()"); c.exec("ROLLBACK")
end
probe.("INSERT into gym_walls (FK -> gyms)", "INSERT INTO gym_walls (gym_id, name, created_at, updated_at) VALUES (1, 'w', '2026-01-01', '2026-01-01')")
probe.("INSERT into gyms (unique index on url_slug, no conflict)", "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('n', 'n', '2026-01-01', '2026-01-01')")
probe.("INSERT ... ON CONFLICT DO NOTHING, conflicting", "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('n', 'gym-1', '2026-01-01', '2026-01-01') ON CONFLICT DO NOTHING")
probe.("UPDATE matching 0 rows", "UPDATE gyms SET name = 'z' WHERE id = -5")
probe.("SELECT ... WHERE false", "SELECT * FROM gyms WHERE false")
probe.("SELECT ... LIMIT 0", "SELECT * FROM gyms LIMIT 0")
probe.("join whose outer side is empty (inner never executed)", "SELECT * FROM gyms g JOIN gym_walls w ON w.gym_id = g.id WHERE g.id = -5")
probe.("EXPLAIN only (planned, not executed)", "EXPLAIN SELECT * FROM climbs WHERE gym_id = 3")
probe.("planner probing an index for a range bound (EXPLAIN only)", "EXPLAIN SELECT * FROM sends s JOIN climbs c ON c.id = s.climb_id WHERE s.id > 49990")
probe.("index-only count", "SELECT count(*) FROM sends WHERE user_id = 7")
probe.("TRUNCATE gym_walls CASCADE (400 rows)", "TRUNCATE gym_walls CASCADE")
probe.("DELETE FROM gyms WHERE id = 50 (referenced by gym_walls FK)", "DELETE FROM gym_walls WHERE gym_id = 50", "DELETE FROM gyms WHERE id = 50")
probe.("SELECT nextval('gyms_id_seq') (sequence only)", "SELECT nextval('gyms_id_seq')")
probe.("SELECT through a view-less function: count via plpgsql DO block", "DO $$ BEGIN PERFORM count(*) FROM climb_sessions; END $$")
probe.("SELECT ... FOR UPDATE (row lock, no data change)", "SELECT id FROM gyms WHERE id = 1 FOR UPDATE")

section "P6 column level: EXPLAIN (VERBOSE, FORMAT JSON) and auto_explain"
q = "SELECT u.name, count(s.id) FROM users u LEFT JOIN sends s ON s.user_id = u.id WHERE u.email LIKE 'user1%' AND s.created_at > '2026-03-01' GROUP BY u.name"
plan = JSON.parse(c.exec("EXPLAIN (VERBOSE, FORMAT JSON) #{q}").getvalue(0, 0))
cols = Hash.new { |h, k| h[k] = [] }
walk = lambda do |n|
  if n["Relation Name"]
    text = [n["Output"], n["Filter"], n["Index Cond"], n["Recheck Cond"], n["Hash Cond"], n["Join Filter"]].flatten.compact.join(" ")
    cols[n["Relation Name"]] |= text.scan(/\b#{n["Alias"]}\.(\w+)/).flatten
  end
  (n["Plans"] || []).each(&walk)
end
walk.(plan[0]["Plan"])
puts "  query: #{q}"
puts "  columns per table recovered from the plan: #{cols.inspect}"
puts "  (sends: the query only needs id, user_id, created_at; the Seq Scan node emits the whole row, so the plan over-reports)"
loaded = begin
  c.exec("LOAD 'auto_explain'"); c.exec("SET auto_explain.log_min_duration = 0; SET auto_explain.log_verbose = on; SET auto_explain.log_format = json; SET auto_explain.log_nested_statements = on; SET client_min_messages = log")
  true
rescue PG::Error => e
  puts "  auto_explain: #{e.message.lines.first}"; false
end
if loaded
  notices = []
  c.set_notice_processor { |m| notices << m }
  c.exec("INSERT INTO gym_walls (gym_id, name, created_at, updated_at) VALUES (1, 'ae', '2026-01-01', '2026-01-01')")
  c.exec(q)
  c.exec("SET client_min_messages = warning"); c.exec("SET auto_explain.log_min_duration = -1")
  rels = notices.join.scan(/"Relation Name": "(\w+)"/).flatten.uniq
  puts "  auto_explain (session LOAD, plans sent to the client as LOG messages): #{notices.size} plans for 2 statements; relations named in them: #{rels.inspect}"
  puts "    (the INSERT's foreign-key check on gyms #{rels.include?("gyms") ? "IS" : "is NOT"} in the logged plans)"
end

section "P7 row-level READ set: predicate locks under SERIALIZABLE (pg_locks, mode SIReadLock)"
c.exec("BEGIN ISOLATION LEVEL SERIALIZABLE")
c.exec("SELECT name FROM gyms WHERE id = 7")
c.exec("SELECT count(*) FROM gym_walls WHERE gym_id = 7")
c.exec("SELECT count(*) FROM climb_sessions")
c.exec("SELECT * FROM sends WHERE id = 5")
c.exec("SELECT id FROM users WHERE id BETWEEN 10 AND 12")
r = c.exec("select relation::regclass rel, locktype, count(*) n, min(page) p, min(tuple) t from pg_locks where mode = 'SIReadLock' and pid = pg_backend_pid() group by 1, 2 order by 1, 2")
r.each { |x| puts "  #{x["rel"].ljust(40)} #{x["locktype"].ljust(9)} locks=#{x["n"]} (e.g. page=#{x["p"]} tuple=#{x["t"]})" }
c.exec("ROLLBACK")

section "P8 row-level WRITE set"
c.exec("BEGIN"); run_small(c)
w = c.exec("select 'users' t, count(*) from users where xmin::text = txid_current()::text union all select 'sends', count(*) from sends where xmin::text = txid_current()::text union all select 'climbs', count(*) from climbs where xmin::text = txid_current()::text")
puts "  rows whose xmin = this transaction (visible versions written by it): #{w.values.map { |t, n| "#{t}=#{n}" }.join(" ")}  (misses deletes; with savepoints the xmin is a subtransaction id, see below)"
c.exec("SAVEPOINT s"); c.exec("INSERT INTO users (name, created_at, updated_at) VALUES ('sub', '2026-01-01', '2026-01-01')")
puts "  after one more INSERT inside a SAVEPOINT: users rows with xmin = txid_current(): #{c.exec("select count(*) from users where xmin::text = txid_current()::text").getvalue(0, 0)} (the new row has xmin=#{c.exec("select xmin from users where name='sub'").getvalue(0, 0)}, txid_current=#{c.exec("select txid_current()").getvalue(0, 0)})"
c.exec("ROLLBACK")
begin
  c.exec("SELECT pg_create_logical_replication_slot('hermetic_slot', 'test_decoding')")
  c.exec("BEGIN"); run_small(c); c.exec("ROLLBACK")
  run_small(c) # autocommit: committed
  ch = c.exec("SELECT data FROM pg_logical_slot_get_changes('hermetic_slot', NULL, NULL)").column_values(0)
  rows = ch.grep(/^table /)
  puts "  logical decoding (test_decoding) for workload run once committed + once rolled back: #{rows.size} row changes: #{rows.map { |x| x[/^table (\S+) (\w+)/] && "#{$2} #{$1.sub("public.", "").chomp(":")}" }.tally.inspect}"
  puts "    e.g. #{rows.last[0, 150]}"
  puts "    => exact row-level write set, but only for COMMITTED transactions: the rolled-back run produced nothing"
rescue PG::Error => e
  puts "  logical decoding unavailable: #{e.message.lines.first.strip} (wal_level=#{c.exec("show wal_level").getvalue(0, 0)})"
ensure
  c.exec("SELECT pg_drop_replication_slot('hermetic_slot')") rescue nil
end

section "P9 pg_stat_statements"
c.close; c = fresh
begin
  c.exec("CREATE EXTENSION IF NOT EXISTS pg_stat_statements"); c.exec("SELECT pg_stat_statements_reset()")
  c.exec("BEGIN"); run_small(c); c.exec("ROLLBACK")
  r = c.exec("select calls, rows, shared_blks_hit + shared_blks_read blks, left(query, 90) q from pg_stat_statements where dbid = (select oid from pg_database where datname = current_database()) and query !~ 'pg_stat_statements' order by query")
  puts "  #{r.ntuples} entries for the 9 statements + BEGIN/ROLLBACK (normalised text, calls, rows, buffers; no table or column list):"
  r.first(4).each { |x| puts "    calls=#{x["calls"]} rows=#{x["rows"]} blks=#{x["blks"]} #{x["q"]}" }
rescue PG::Error => e
  puts "  pg_stat_statements unavailable: #{e.message.lines.first.strip}"
end

section "overhead of reading the counters"
c.exec("BEGIN"); run_small(c)
t1 = stats(200.times.map { ms { c.exec(XACT) } })
both = "select relname, coalesce(a.seq_scan,0)+coalesce(x.seq_scan,0) from pg_stat_user_tables a join pg_stat_xact_user_tables x using (relid, relname)"
t2 = stats(200.times.map { ms { c.exec("select pg_stat_clear_snapshot()"); c.exec(both) } })
c.exec("ROLLBACK")
puts "  pg_stat_xact_user_tables (non-zero rows) query: #{t1}"
puts "  pg_stat_clear_snapshot + cumulative JOIN xact views over all 191 tables: #{t2}"
c.close; drop_db("hermetic_q")
