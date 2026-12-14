# Experiment 1: cost of resetting a real Postgres database (Crux schema) to a fixed state,
# and whether each method restores an identical state (rows + sequences).
# Run: bin/docker-dev ruby experiments/exact-tests/postgres/exp1_reset.rb
require_relative "lib"
res = {}
N_CLONE = (ENV["N_CLONE"] || 10).to_i

%w[hermetic_tpl_empty hermetic_tpl_seed].each do |tpl|
  short = tpl.sub("hermetic_tpl_", "")
  size = admin.exec("select pg_database_size('#{tpl}')").getvalue(0, 0).to_i
  res["#{short}: template size MB"] = (size / 1e6).round(1)

  # (a) transaction rollback
  clone_db("hermetic_x1", tpl)
  c = connect("hermetic_x1")
  run_small(c.tap { |x| x.exec("BEGIN") }); c.exec("ROLLBACK") # warm caches
  res["#{short}: (a) BEGIN+ROLLBACK, empty txn"] = stats(500.times.map { ms { c.exec("BEGIN"); c.exec("ROLLBACK") } })
  wl = []; rb = []
  500.times { c.exec("BEGIN"); wl << ms { run_small(c) }; rb << ms { c.exec("ROLLBACK") } }
  res["#{short}: (a) small workload (9 stmts) inside txn"] = stats(wl)
  res["#{short}: (a) ROLLBACK after small workload"] = stats(rb)
  c.exec("BEGIN")
  res["#{short}: (a) SAVEPOINT+workload+ROLLBACK TO, reset part only"] = stats(300.times.map { c.exec("SAVEPOINT s"); run_small(c); ms { c.exec("ROLLBACK TO SAVEPOINT s") } })
  c.exec("ROLLBACK")
  c.close

  # (b) template clone
  { "default (WAL_LOG)" => nil, "WAL_LOG" => "WAL_LOG", "FILE_COPY" => "FILE_COPY" }.each do |label, strat|
    cr = []; dr = []; first = []
    N_CLONE.times do
      drop_db("hermetic_x2")
      cr << ms { admin.exec("CREATE DATABASE hermetic_x2 TEMPLATE #{tpl}#{" STRATEGY #{strat}" if strat}") }
      first << ms { x = connect("hermetic_x2"); x.exec("select count(*) from users"); x.close }
      dr << ms { admin.exec("DROP DATABASE hermetic_x2") }
    end
    res["#{short}: (b) CREATE DATABASE TEMPLATE #{label}"] = stats(cr)
    res["#{short}: (b) first connect+query on clone (#{label})"] = stats(first)
    res["#{short}: (b) DROP DATABASE (#{label})"] = stats(dr)
  end

  # (c) truncate
  tables = with_db(tpl) { |x| user_tables(x) } - %w[schema_migrations ar_internal_metadata]
  list = tables.map { |t| %("#{t}") }.join(", ")
  tr_full = []; tr_dirty = []; tr_noid = []; del = []
  5.times do
    clone_db("hermetic_x3", tpl); c = connect("hermetic_x3")
    tr_full << ms { c.exec("TRUNCATE #{list} RESTART IDENTITY CASCADE") }   # template data -> empty
    run_small(c)
    tr_dirty << ms { c.exec("TRUNCATE #{list} RESTART IDENTITY CASCADE") }  # after a small workload on empty tables
    run_small(c)
    tr_noid << ms { c.exec("TRUNCATE #{list} CASCADE") }
    run_small(c)
    del << ms { c.exec("BEGIN; SET CONSTRAINTS ALL DEFERRED; DELETE FROM sends; DELETE FROM climbs; DELETE FROM gym_walls; DELETE FROM gyms; DELETE FROM users; COMMIT") }
    c.close
  end
  res["#{short}: (c) TRUNCATE all #{tables.size} tables RESTART IDENTITY CASCADE (from template contents)"] = stats(tr_full)
  res["#{short}: (c) same, tables empty except small workload"] = stats(tr_dirty)
  res["#{short}: (c) TRUNCATE all, no RESTART IDENTITY"] = stats(tr_noid)
  res["#{short}: (c) DELETE FROM the 5 dirty tables only"] = stats(del)
end

# ---- State identity after each reset method -------------------------------------------------
ident = {}
tpl = "hermetic_tpl_seed"
ref = with_db(tpl) { |x| logical_dump(x) }
check = lambda do |label, c|
  d = logical_dump(c)
  bad = diff_dumps(ref, d)
  seqdiff = (d["__sequences"] - ref["__sequences"]).first(3)
  ident[label] = { identical: bad.empty?, differing: bad.first(6), sequence_examples: seqdiff }
end

clone_db("hermetic_x4", tpl); c = connect("hermetic_x4")
check.call("fresh clone (default strategy), untouched", c)
c.exec("BEGIN"); run_small(c); c.exec("ROLLBACK")
check.call("workload in txn + ROLLBACK", c)
c.close

clone_db("hermetic_x4", tpl); c = connect("hermetic_x4")
c.exec("BEGIN"); run_small(c); c.exec("ROLLBACK")
# discipline: put every sequence back to the template's value
with_db(tpl) { |x| x.exec("select sequencename, last_value from pg_sequences").to_a }.each do |r|
  c.exec(r["last_value"] ? "SELECT setval('#{r["sequencename"]}', #{r["last_value"]}, true)" : "ALTER SEQUENCE #{r["sequencename"]} RESTART")
end
check.call("workload in txn + ROLLBACK + setval every sequence to template value", c)
c.close

clone_db("hermetic_x4", tpl, strategy: "FILE_COPY"); c = connect("hermetic_x4")
run_small(c); c.close
clone_db("hermetic_x4", tpl, strategy: "FILE_COPY"); c = connect("hermetic_x4")
check.call("workload committed, then DROP + re-clone (FILE_COPY)", c); c.close

# truncate-based: reference is the empty template
ref = with_db("hermetic_tpl_empty") { |x| logical_dump(x) }
tables = with_db("hermetic_tpl_empty") { |x| user_tables(x) } - %w[schema_migrations ar_internal_metadata]
list = tables.map { |t| %("#{t}") }.join(", ")
clone_db("hermetic_x4", "hermetic_tpl_empty"); c = connect("hermetic_x4")
run_small(c); c.exec("TRUNCATE #{list} CASCADE")
check.call("[empty tpl] workload committed + TRUNCATE all (no RESTART IDENTITY)", c)
run_small(c); c.exec("TRUNCATE #{list} RESTART IDENTITY CASCADE")
check.call("[empty tpl] workload committed + TRUNCATE all RESTART IDENTITY", c)
run_small(c); c.exec("BEGIN; DELETE FROM sends; DELETE FROM climbs; DELETE FROM gyms; DELETE FROM users; COMMIT")
check.call("[empty tpl] workload committed + DELETE FROM dirty tables", c)
c.close
drop_db("hermetic_x1"); drop_db("hermetic_x2"); drop_db("hermetic_x3"); drop_db("hermetic_x4")

puts "== timings (ms) =="
res.each { |k, v| puts "#{k.ljust(95)} #{v.is_a?(Hash) ? v.map { |a, b| "#{a}=#{b}" }.join(" ") : v}" }
puts "\n== state identical to template after reset? (logical rows of all tables + all sequences) =="
ident.each { |k, v| puts "#{k.ljust(75)} identical=#{v[:identical]} differing=#{v[:differing].inspect} #{v[:sequence_examples].inspect}" }
File.write(File.join(__dir__, "results", "exp1_#{ENV["LABEL"] || "main"}.json"), JSON.pretty_generate(timings: res, identity: ident))
