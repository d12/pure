# Summarises results/track*.json. Run: ruby experiments/exact-tests/postgres/exp4_summarise.rb [file]
require "json"
d = JSON.parse(File.read(ARGV[0] || File.join(__dir__, "results", "track.json")))
n = d["total_tables"]
puts "schema tables: #{n}; observe overhead total: #{d["observe_overhead_s"]}s over #{d["examples"].size} examples"
puts "| spec file | examples | SQL stmts | tables read (pg) | tables written (pg) | touched / #{n} | in pg counters, not in SQL text | in SQL text, no pg activity |"
puts "|---|---|---|---|---|---|---|---|"
d["files"].each do |f, v|
  puts "| #{f.sub("./spec/", "")} | #{v["examples"]} | #{v["sql_statements"]} | #{v["pg_read"].size} | #{v["pg_written"].size} | #{v["pg_touched"]} (#{(100.0 * v["pg_touched"] / n).round(1)}%) | #{v["in_pg_not_sql"].join(", ")} | #{v["in_sql_not_pg"].join(", ")} |"
end
puts
d["files"].each { |f, v| puts "#{f.sub("./spec/", "")}\n  read:    #{v["pg_read"].join(", ")}\n  written: #{v["pg_written"].join(", ")}" }
ex = d["examples"].map { |e| e["tables_touched"] }.sort
puts "\nper example: tables touched min=#{ex.first} median=#{ex[ex.size / 2]} max=#{ex.last}; examples touching 0 tables: #{ex.count(0)}/#{ex.size}"
all = d["files"].values.flat_map { |v| v["pg_read"] | v["pg_written"] }
puts "union over these files: #{all.uniq.size} tables; most common: #{all.tally.sort_by { |_, c| -c }.first(8).map { |t, c| "#{t}(#{c})" }.join(", ")}"
