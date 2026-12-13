# Experiment 4b: per-spec-file table read/write sets, with no change to spec/ files.
#   bin/docker-rspec -r ./experiments/exact-tests/postgres/track_tables.rb spec/models/gym_chain_spec.rb ...
# Writes JSON to $HERMETIC_TRACK_OUT (default experiments/exact-tests/postgres/results/track.json).
#
# Two independent sources:
#  1. Postgres' own counters: for every user table, cumulative (pg_stat_user_tables, flushed) + pending in this
#     backend (pg_stat_xact_user_tables). The sum is monotonic whatever the flush timing, and the pending part is
#     readable inside the (never committed) test transaction. Observed after every example; the delta since the
#     previous observation is attributed to the example's spec file (so it includes before(:context)/before_all work).
#  2. The SQL text Rails sent (sql.active_record), table names pulled out with a regex.
require "json"
require "set"

module HermeticTrack
  COUNTERS = %w[seq_scan idx_scan n_tup_ins n_tup_upd n_tup_del].freeze
  SQL = <<~Q.freeze
    select a.relname,
           coalesce(a.seq_scan, 0) + coalesce(x.seq_scan, 0), coalesce(a.idx_scan, 0) + coalesce(x.idx_scan, 0),
           a.n_tup_ins + x.n_tup_ins, a.n_tup_upd + x.n_tup_upd, a.n_tup_del + x.n_tup_del
    from pg_stat_user_tables a join pg_stat_xact_user_tables x using (relid)
  Q

  class << self
    attr_reader :files, :examples, :overhead

    def reset!
      @files = Hash.new { |h, k| h[k] = { examples: 0, counters: Hash.new { |hh, t| hh[t] = Hash.new(0) }, sql_read: Set.new, sql_written: Set.new, sql_statements: 0 } }
      @examples = []
      @overhead = 0.0
      @sql_read = Set.new; @sql_written = Set.new; @sql_n = 0
      @last = nil
    end

    def raw = ActiveRecord::Base.connection.raw_connection

    def observe
      t = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      c = raw
      c.exec("select pg_stat_clear_snapshot()")
      now = c.exec(SQL).values.to_h { |r| [r[0], r[1..].map(&:to_i)] }
      delta = {}
      if @last
        now.each do |table, v|
          d = v.zip(@last[table] || [0] * 5).map { |a, b| a - b }
          delta[table] = d if d.any? { |n| n != 0 }
        end
      end
      @last = now
      @overhead += Process.clock_gettime(Process::CLOCK_MONOTONIC) - t
      delta
    end

    def sql(event)
      p = event.payload
      return if p[:name] == "SCHEMA" || p[:cached]
      s = p[:sql]
      return if s =~ /\A\s*(BEGIN|COMMIT|ROLLBACK|SAVEPOINT|RELEASE|SET|SHOW)/i
      @sql_n += 1
      target = s[/\A\s*(?:INSERT\s+INTO|UPDATE|DELETE\s+FROM)\s+"?(\w+)"?/i, 1]
      @sql_written << target if target
      s.scan(/(?:FROM|JOIN)\s+"?(\w+)"?/i) { |(t)| @sql_read << t unless t == target && s =~ /\A\s*DELETE/i && s.scan(/FROM/i).size == 1 }
      @sql_read << target if target && s =~ /\A\s*(UPDATE|DELETE)/i # UPDATE/DELETE read the rows they change
    end

    def finish_example(example)
      file = example.example_group.parent_groups.last.metadata[:file_path]
      delta = observe
      f = @files[file]
      f[:examples] += 1
      delta.each { |table, d| COUNTERS.each_with_index { |name, i| f[:counters][table][name] += d[i] } }
      f[:sql_read].merge(@sql_read); f[:sql_written].merge(@sql_written); f[:sql_statements] += @sql_n
      @examples << { file: file, example: example.full_description[0, 80], tables_touched: delta.size,
                     read: delta.count { |_, d| d[0] + d[1] > 0 }, written: delta.count { |_, d| d[2] + d[3] + d[4] > 0 }, sql: @sql_n }
      @sql_read = Set.new; @sql_written = Set.new; @sql_n = 0
    end

    def report
      known = raw.exec("select tablename from pg_tables where schemaname = 'public'").column_values(0)
      out = { total_tables: known.size, observe_overhead_s: @overhead.round(3), files: {}, examples: @examples }
      @files.each do |file, f|
        read = f[:counters].select { |_, c| c["seq_scan"] + c["idx_scan"] > 0 }.keys.sort
        written = f[:counters].select { |_, c| c["n_tup_ins"] + c["n_tup_upd"] + c["n_tup_del"] > 0 }.keys.sort
        out[:files][file] = {
          examples: f[:examples], sql_statements: f[:sql_statements],
          pg_read: read, pg_written: written, pg_touched: (read | written).size,
          sql_read: (f[:sql_read].to_a & known).sort, sql_written: (f[:sql_written].to_a & known).sort,
          in_pg_not_sql: ((read | written) - f[:sql_read].to_a - f[:sql_written].to_a).sort,
          in_sql_not_pg: ((f[:sql_read].to_a | f[:sql_written].to_a) & known - read - written).sort,
          counters: f[:counters],
        }
      end
      path = ENV["HERMETIC_TRACK_OUT"] || File.join(__dir__, "results", "track.json")
      File.write(path, JSON.pretty_generate(out))
      warn "[hermetic-track] #{@files.size} files, observe overhead #{@overhead.round(3)}s -> #{path}"
    end
  end
end

unless ENV["HERMETIC_TRACK"] == "0"
  RSpec.configure do |config|
    config.before(:suite) do
      HermeticTrack.reset!
      ActiveSupport::Notifications.subscribe("sql.active_record") { |*args| HermeticTrack.sql(ActiveSupport::Notifications::Event.new(*args)) }
      HermeticTrack.observe # baseline: everything Rails did while booting is excluded
    end
    # Runs inside the example's transaction (rspec-rails opens/rolls it back in an around hook).
    config.after(:each) { |example| HermeticTrack.finish_example(example) }
    config.after(:suite) { HermeticTrack.report }
  end
end
