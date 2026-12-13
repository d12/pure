# Experiment 3: determinism check harness.
# Runs one SQL workload (mixed statements on the Crux schema) from a fresh clone of a fixed template, records
# every statement's result rows plus a canonical (sorted) dump of all tables and sequences, repeats, and diffs.
# Each hazard class has a mitigation that can be toggled.
# Run: bin/docker-dev bundle exec ruby experiments/exact-tests/postgres/exp3_harness.rb
require_relative "lib"
TPL = "hermetic_tpl_h"
MITIGATIONS = %i[clock seed uuid sysattr order parallel float serial].freeze
T0 = "'2026-06-01 12:00:00'"

# Template: seed rows + sends inflated to 500k rows so parallel plans are chosen. Built once.
unless admin.exec("select 1 from pg_database where datname='#{TPL}'").ntuples == 1
  clone_db(TPL, "hermetic_tpl_seed")
  with_db(TPL) do |c|
    c.exec("INSERT INTO sends (user_id, climb_id, created_at, updated_at) SELECT (i * 13 % 2000) + 1, (i * 31 % 5000) + 1, timestamp '2026-03-01' + (i || ' seconds')::interval, timestamp '2026-03-01' + (i || ' seconds')::interval FROM generate_series(50001, 500000) i")
    c.exec("VACUUM ANALYZE")
  end
end

# [hazard tag or nil, naive SQL, mitigated SQL (nil = same)]
def workload
  ins_user = ->(n, ts) { "INSERT INTO users (name, email, created_at, updated_at) VALUES ('h#{n}', 'h#{n}@example.test', #{ts}, #{ts}) RETURNING id, created_at" }
  [
    [:clock, ins_user.(1, "now()"), ins_user.(1, T0)],
    [nil, "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('HG', 'hg', #{T0}, #{T0}) RETURNING id"],
    [nil, "INSERT INTO gym_walls (gym_id, name, created_at, updated_at) SELECT id, 'HW', #{T0}, #{T0} FROM gyms WHERE url_slug = 'hg' RETURNING id, gym_id"],
    [nil, "INSERT INTO climbs (gym_id, poster_id, grade, name, created_at, updated_at) SELECT g.id, u.id, 'V' || n, 'hc' || n, #{T0}, #{T0} FROM gyms g, users u, generate_series(1, 5) n WHERE g.url_slug = 'hg' AND u.name = 'h1' RETURNING id, grade"],
    [:seed, "INSERT INTO climbs (gym_id, poster_id, grade, name, created_at, updated_at) SELECT g.id, 1, 'V' || floor(random() * 10)::int, 'rnd', #{T0}, #{T0} FROM gyms g WHERE g.url_slug = 'hg' RETURNING grade", nil],
    [nil, "INSERT INTO sends (user_id, climb_id, created_at, updated_at) SELECT u.id, c.id, #{T0}, #{T0} FROM users u, climbs c WHERE u.name = 'h1' AND c.name LIKE 'hc%' RETURNING id"],
    [:clock, "UPDATE climbs SET updated_at = clock_timestamp() WHERE name = 'hc1' RETURNING updated_at", "UPDATE climbs SET updated_at = #{T0}::timestamp + interval '1 hour' WHERE name = 'hc1' RETURNING updated_at"],
    [:clock, "SELECT count(*) FROM sends WHERE created_at > now() - interval '195 days'", "SELECT count(*) FROM sends WHERE created_at > #{T0}::timestamp - interval '1 day'"],
    [:uuid, "UPDATE users SET uid = gen_random_uuid()::text WHERE name = 'h1' RETURNING uid", "UPDATE users SET uid = md5('h1-uid')::uuid::text WHERE name = 'h1' RETURNING uid"],
    [:sysattr, "SELECT id, xmin FROM gyms WHERE url_slug = 'hg'", "SELECT id FROM gyms WHERE url_slug = 'hg'"],
    [:sysattr, "SELECT txid_current() > 0, txid_current()", "SELECT txid_current() > 0"],
    [nil, "UPDATE gyms SET name = name || '!' WHERE id IN (1, 2, 3)"],
    [:order, "SELECT id, name FROM gyms LIMIT 5", "SELECT id, name FROM gyms ORDER BY id LIMIT 5"],
    [:order, "SELECT id FROM climbs ORDER BY grade LIMIT 8", "SELECT id FROM climbs ORDER BY grade, id LIMIT 8"],
    [:order, "SELECT id FROM sends WHERE id % 40000 = 0", "SELECT id FROM sends WHERE id % 40000 = 0 ORDER BY id"],
    [:order, "SELECT user_id, count(*) FROM sends WHERE user_id < 6 GROUP BY user_id", "SELECT user_id, count(*) FROM sends WHERE user_id < 6 GROUP BY user_id ORDER BY user_id"],
    [:order, "SELECT DISTINCT grade FROM climbs", "SELECT DISTINCT grade FROM climbs ORDER BY grade"],
    [:float, "SELECT sum((id * 0.1)::float8 * power(10, id % 20 - 10)) FROM sends", "SELECT sum((id * 0.1)::numeric * power(10::numeric, id % 20 - 10)) FROM sends"],
    [:float, "SELECT avg(extract(epoch FROM created_at)::float8 / 3.0) FROM sends WHERE user_id % 2 = 0", "SELECT avg(extract(epoch FROM created_at)::numeric / 3) FROM sends WHERE user_id % 2 = 0"],
    [:seed, "SELECT id FROM climbs WHERE gym_id = 7 ORDER BY random() LIMIT 3", nil],
    [nil, "SELECT g.name, count(c.id) FROM gyms g LEFT JOIN climbs c ON c.gym_id = g.id WHERE g.id <= 5 GROUP BY g.id, g.name ORDER BY g.id"],
    [nil, "SELECT u.name, count(s.id) FROM users u JOIN sends s ON s.user_id = u.id WHERE u.id BETWEEN 10 AND 14 GROUP BY u.id, u.name ORDER BY u.id"],
    [nil, "SELECT c.grade, count(*) FROM sends s JOIN climbs c ON c.id = s.climb_id GROUP BY c.grade ORDER BY c.grade"],
    [nil, "DELETE FROM sends WHERE user_id = 3 AND climb_id < 100 RETURNING id", "WITH d AS (DELETE FROM sends WHERE user_id = 3 AND climb_id < 100 RETURNING id) SELECT id FROM d ORDER BY id"],
    [nil, "UPDATE climbs SET name = upper(name) WHERE gym_id = 9 AND id < 500"],
    [nil, "INSERT INTO climb_sessions (user_id, gym_id, date, created_at, updated_at) VALUES (1, 1, '2026-09-09', #{T0}, #{T0}) ON CONFLICT (user_id, gym_id, date) DO NOTHING RETURNING id"],
    [nil, "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('dup', 'gym-1', #{T0}, #{T0}) ON CONFLICT (url_slug) DO NOTHING RETURNING id"],
    [nil, "INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('after-conflict', 'after-conflict', #{T0}, #{T0}) RETURNING id"],
    [nil, "SELECT count(*), min(id), max(id) FROM users WHERE name ILIKE '%user 19%'"],
    [nil, "SELECT name FROM gyms WHERE similarity(name, 'Gym 12') > 0.6 ORDER BY similarity(name, 'Gym 12') DESC, id LIMIT 5"],
    [nil, "BEGIN"],
    [nil, "INSERT INTO users (name, created_at, updated_at) VALUES ('rolled back', #{T0}, #{T0}) RETURNING id"],
    [nil, "ROLLBACK"],
    [nil, "INSERT INTO users (name, created_at, updated_at) VALUES ('after rollback', #{T0}, #{T0}) RETURNING id"],
    [:concurrent, nil, nil], # 2 sessions x 40 inserts into gyms, concurrently (naive) or one after the other (mitigated)
    [nil, "SELECT string_agg(left(name, 2), '' ORDER BY id) FROM gyms WHERE name LIKE 'c_-%'"],
    [nil, "SELECT max(id), count(*) FROM gyms"],
    [:order, "SELECT id FROM users WHERE name LIKE 'h%' OR name LIKE 'after%'", "SELECT id FROM users WHERE name LIKE 'h%' OR name LIKE 'after%' ORDER BY id"],
    [:clock, "SELECT date_trunc('second', max(updated_at)) = date_trunc('second', localtimestamp) FROM climbs WHERE name = 'hc1'", "SELECT max(updated_at) FROM climbs WHERE name = 'hc1'"],
    [nil, "SELECT count(*) FROM sends"],
  ]
end

def concurrent_inserts(db, serial:)
  work = lambda do |tag|
    with_db(db) { |x| 40.times { |i| x.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) VALUES ('#{tag}-#{i}', '#{tag}-#{i}', #{T0}, #{T0})") } }
  end
  serial ? %w[c1 c2].each(&work) : %w[c1 c2].map { |t| Thread.new { work.(t) } }.each(&:join)
end

# start: :clone_file_copy | :clone_wal_log | :rollback_history (same database reused; an earlier test ran and was
# rolled back) | :rollback_history_seqreset (ditto + every sequence put back) | :restore (pg_dump/psql load + ANALYZE)
def one_run(on, start: :clone_file_copy, name: "hermetic_h1")
  t_reset = ms do
    case start
    when :clone_file_copy then clone_db(name, TPL, strategy: "FILE_COPY")
    when :clone_wal_log then clone_db(name, TPL, strategy: "WAL_LOG")
    when :restore
      drop_db(name); admin.exec("CREATE DATABASE #{name} TEMPLATE template0")
      dump = File.join(__dir__, "dumps", "tpl_h.sql")
      system({ "PGPASSWORD" => "password" }, "pg_dump -h 127.0.0.1 -p #{PGOPTS[:port]} -U rails -d #{TPL} -f #{dump}") unless File.exist?(dump)
      system({ "PGPASSWORD" => "password" }, "psql -qX -h 127.0.0.1 -p #{PGOPTS[:port]} -U rails -d #{name} -f #{dump}", out: File::NULL)
      with_db(name) { |c| c.exec("ANALYZE") }
    when :rollback_history, :rollback_history_seqreset
      clone_db(name, TPL, strategy: "FILE_COPY")
      with_db(name) do |c|
        c.exec("BEGIN")
        c.exec("INSERT INTO gyms (name, url_slug, created_at, updated_at) SELECT 'p' || i, 'p' || i, #{T0}, #{T0} FROM generate_series(1, 30) i")
        c.exec("INSERT INTO users (name, created_at, updated_at) SELECT 'p' || i, #{T0}, #{T0} FROM generate_series(1, 30) i")
        c.exec("UPDATE gyms SET name = name || '?' WHERE id < 20")
        c.exec("DELETE FROM sends WHERE id < 2000")
        c.exec("ROLLBACK")
        if start == :rollback_history_seqreset
          seqs = with_db(TPL) { |t| t.exec("select sequencename, last_value from pg_sequences").to_a }
          seqs.each { |r| c.exec(r["last_value"] ? "SELECT setval('#{r["sequencename"]}', #{r["last_value"]}, true)" : "ALTER SEQUENCE #{r["sequencename"]} RESTART") }
        end
      end
    end
  end
  c = connect(name)
  c.exec("SELECT setseed(0.42)") if on.include?(:seed)
  c.exec("SET max_parallel_workers_per_gather = 0") if on.include?(:parallel)
  results = []
  t_work = ms do
    workload.each_with_index do |(hazard, naive, fixed), i|
      if hazard == :concurrent
        concurrent_inserts(name, serial: on.include?(:serial))
        results << [i, :concurrent, "(2 sessions x 40 inserts)", []]
        next
      end
      sql = hazard && on.include?(hazard) && fixed ? fixed : naive
      sql = fixed if hazard.nil? && fixed && on.include?(:order) # ordering fix on an otherwise plain statement
      r = c.exec(sql)
      results << [i, hazard, naive, r.values]
    end
  end
  dump = nil
  t_dump = ms { dump = logical_dump(c) }
  c.close
  { results: results, dump: dump, t_reset: t_reset, t_work: t_work, t_dump: t_dump }
end

def compare(a, b, as_sets: false)
  norm = ->(rows) { as_sets ? rows.sort_by(&:to_s) : rows }
  stmts = a[:results].zip(b[:results]).select { |x, y| norm.(x[3]) != norm.(y[3]) }.map { |x, _| x }
  tables = diff_dumps(a[:dump], b[:dump])
  { stmts: stmts, tables: tables }
end

def trial(label, on, start_a: :clone_file_copy, start_b: :clone_file_copy, pairs: 3, as_sets: false, verbose: false)
  diffs = []; times = []
  pairs.times do
    a = one_run(on, start: start_a); b = one_run(on, start: start_b)
    diffs << compare(a, b, as_sets: as_sets)
    times << [a, b].map { |r| [r[:t_reset], r[:t_work], r[:t_dump]] }
  end
  stmt_ids = diffs.flat_map { |d| d[:stmts].map { |s| s[0] } }.uniq.sort
  tables = diffs.flat_map { |d| d[:tables] }.uniq.sort
  by_hazard = diffs.flat_map { |d| d[:stmts] }.uniq { |s| s[0] }.group_by { |s| s[1] || :none }.transform_values(&:size)
  identical = stmt_ids.empty? && tables.empty?
  puts "#{label.ljust(62)} #{identical ? "IDENTICAL" : "DIFFERENT"}  stmts differing: #{stmt_ids.size}/#{workload.size} #{by_hazard.empty? ? "" : by_hazard.inspect}  tables differing: #{tables.inspect}"
  if verbose
    diffs.flat_map { |d| d[:stmts] }.uniq { |s| s[0] }.sort_by(&:first).each { |i, h, sql, _| puts "      ##{i} [#{h || "plain"}] #{sql[0, 110]}" }
  end
  $times = times
  identical
end

all = MITIGATIONS
puts "workload: #{workload.size} statements; template #{TPL} = #{admin.exec("select pg_size_pretty(pg_database_size('#{TPL}'))").getvalue(0, 0)}; 3 pairs of runs per line; exact comparison incl. row order unless noted\n\n"
puts "-- both runs start from a FILE_COPY clone --"
trial("no mitigations", [], verbose: true)
trial("no mitigations, results compared as sets", [], as_sets: true)
trial("ALL mitigations", all)
t = $times.flatten(1); puts "      (per run, median ms: reset/clone=#{stats(t.map { |x| x[0] })[:median]} workload=#{stats(t.map { |x| x[1] })[:median]} canonical dump of 191 tables=#{stats(t.map { |x| x[2] })[:median]})"
puts "-- leave one mitigation out --"
all.each { |m| trial("all except #{m}", all - [m]) }
puts "-- only one mitigation on --"
all.each { |m| trial("only #{m}", [m]) }
puts "-- start state produced differently for run B (run A = FILE_COPY clone), ALL mitigations --"
trial("B = WAL_LOG clone", all, start_b: :clone_wal_log, pairs: 2)
trial("B = pg_dump/psql restore + ANALYZE", all, start_b: :restore, pairs: 2)
trial("B = reused db: earlier test rolled back", all, start_b: :rollback_history, pairs: 2, verbose: true)
trial("B = reused db: rolled back + sequences reset", all, start_b: :rollback_history_seqreset, pairs: 2, verbose: true)
puts "-- same, but WITHOUT the order mitigation (does physical history leak into unordered results?) --"
trial("B = WAL_LOG clone, all except order", all - [:order], start_b: :clone_wal_log, pairs: 2, verbose: true)
trial("B = restore + ANALYZE, all except order", all - [:order], start_b: :restore, pairs: 2, verbose: true)
trial("B = rolled back + seq reset, all except order", all - [:order], start_b: :rollback_history_seqreset, pairs: 2, verbose: true)
drop_db("hermetic_h1")
