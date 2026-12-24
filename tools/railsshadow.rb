# Runs recorded production requests (tools/railslog.py) through the Rails app itself, offline, against a private copy of
# the database, and writes what it answered and which rows it changed, for tools/shadow.py to hold the Pure port to
# (docs/shadow-replay.md).
#
#   DATABASE_URL=...copy... SHADOW_IN=requests.jsonl SHADOW_OUT=traces.jsonl SHADOW_SQL=schema.sh \
#     bin/rails runner /path/to/pure/tools/railsshadow.rb
#
# Each request runs in one transaction that is then rolled back, so every request starts from the same rows: the copy as
# it was exported for Pure.  Nothing outside may notice:
#   - it refuses a database without the table pure_shadow_copy, which only whoever made the copy creates;
#   - every outgoing connection but to that database and a loopback Redis is refused in this process (run it in a network
#     with no way out as well: a C library could connect by itself);
#   - Sidekiq jobs and mail are kept in memory and dropped, never pushed or sent.
# The clock is frozen at one instant for the whole run (SHADOW_NOW, ISO 8601; default: now).  New rows get max(id) + 1.
# Changed rows come from a trigger on every table SHADOW_SQL exports (the \copy lines tools/railsschema.py writes), read
# back as the same COPY lines before the rollback, so the cost of a request does not grow with the database.
require "json"
require "socket"
require "active_support/testing/time_helpers"
require "action_dispatch/testing/integration"
require "warden/test/helpers"
require "sidekiq/testing" if defined?(Sidekiq)

module PureShadow
  COPIES = File.read(ENV.fetch("SHADOW_SQL")).scan(/^\\copy \((SELECT .*? FROM "([^"]+)") (ORDER BY [^)]*)\) TO/).to_h { |sql, t, order| [t, [sql, order]] }
  KEEP = %w[content-type location cache-control set-cookie]
  class Refused < SocketError; end

  # only the copy's host and loopback; a port's outgoing call fails here as it does in tools/shadow.py
  module Guard
    class << self
      attr_accessor :hosts, :refused
      def check(host)
        h = host.to_s
        return if h.empty? || h.start_with?("/") || hosts.include?(h) || h == "localhost" || (IPAddr.new(h).loopback? rescue false)
        self.refused += 1
        raise Refused, "shadow: outgoing connection refused"
      end
    end
    module Tcp
      def initialize(host, *rest, **kw, &b)
        Guard.check(host)
        super
      end
    end
    module Sock
      def connect(addr, *rest)
        a = addr.is_a?(Addrinfo) ? addr : (Addrinfo.new(addr) rescue nil)
        Guard.check(a.ip_address) if a&.ip?
        super
      end
      def connect_nonblock(addr, *rest, **kw)
        a = addr.is_a?(Addrinfo) ? addr : (Addrinfo.new(addr) rescue nil)
        Guard.check(a.ip_address) if a&.ip?
        super
      end
    end
  end

  class << self
    include ActiveSupport::Testing::TimeHelpers
    include Warden::Test::Helpers

    def conn = ActiveRecord::Base.connection
    def raw = conn.raw_connection
    def quote(t) = conn.quote_table_name(t)

    def prepare
      abort "shadow: this database has no table pure_shadow_copy: create it in the copy, never in production" unless conn.table_exists?("pure_shadow_copy")
      cfg = ActiveRecord::Base.connection_db_config.configuration_hash
      Guard.hosts = [cfg[:host].to_s]
      Guard.hosts += Addrinfo.getaddrinfo(cfg[:host], nil).map(&:ip_address) if cfg[:host].present?
      Guard.refused = 0
      TCPSocket.prepend(Guard::Tcp)
      Socket.prepend(Guard::Sock)
      Sidekiq::Testing.fake! if defined?(Sidekiq)
      redis = ENV["REDIS_URL"].to_s
      abort "shadow: REDIS_URL must be a loopback Redis" unless redis.empty? || %w[localhost 127.0.0.1 ::1].include?(URI(redis).hostname)
      ActionMailer::Base.delivery_method = :test
      ActiveJob::Base.queue_adapter = :test if defined?(ActiveJob)
      ActionController::Base.allow_forgery_protection = false # the log holds no token
      Rack::Attack.enabled = false if defined?(Rack::Attack) # thousands of requests in one frozen minute
      Warden.test_mode!
      conn.execute(<<~SQL)
        SET client_min_messages TO warning;
        CREATE UNLOGGED TABLE IF NOT EXISTS pure_shadow_log (tab text, op text, row_ jsonb);
        CREATE OR REPLACE FUNCTION pure_shadow_note() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN
          IF TG_OP <> 'INSERT' THEN INSERT INTO pure_shadow_log VALUES (TG_TABLE_NAME, TG_OP, to_jsonb(OLD)); END IF;
          IF TG_OP <> 'DELETE' THEN INSERT INTO pure_shadow_log VALUES (TG_TABLE_NAME, TG_OP, to_jsonb(NEW)); END IF;
          RETURN NULL;
        END $$;
      SQL
      COPIES.each_key do |t|
        conn.execute("DROP TRIGGER IF EXISTS pure_shadow ON #{quote(t)}; CREATE TRIGGER pure_shadow AFTER INSERT OR UPDATE OR DELETE ON #{quote(t)} FOR EACH ROW EXECUTE FUNCTION pure_shadow_note()")
      end
      pin(COPIES.keys)
    end

    def pin(tables) # the next id is max(id) + 1, as a Pure table's (setval is not undone by a rollback)
      tables.each do |t|
        next unless COPIES[t][0].start_with?('SELECT "id"') && (seq = conn.select_value("SELECT pg_get_serial_sequence(#{conn.quote(t)}, 'id')"))
        max = conn.select_value("SELECT max(id) FROM #{quote(t)}").to_i
        conn.execute(max < 1 ? "SELECT setval(#{conn.quote(seq)}, 1, false)" : "SELECT setval(#{conn.quote(seq)}, #{max})")
      end
    end

    # table -> the rows it changed as they are now ("put", COPY lines) and the keys of those that are gone ("del")
    def changes
      return {} if raw.transaction_status == PG::PQTRANS_INERROR # a statement failed outside any savepoint: in production nothing was kept
      noted = conn.select_rows("SELECT tab, row_ FROM pure_shadow_log").group_by(&:first)
      return {} if noted.empty?
      raw.exec("SET LOCAL DateStyle TO ISO; SET LOCAL TimeZone TO 'UTC'; SET LOCAL bytea_output TO hex; SET LOCAL extra_float_digits TO 1")
      noted.to_h do |t, rows|
        sql, order = COPIES[t]
        keys = rows.map { |_, r| r = JSON.parse(r); r.key?("id") ? r.slice("id") : r.select { |k, v| k.end_with?("_id") && v.is_a?(Integer) } }.uniq
        del = []
        put = keys.sum(+"") do |k|
          where = k.map { |c, v| "#{conn.quote_column_name(c)} = #{v.is_a?(Integer) ? v : conn.quote(v)}" }.join(" AND ")
          out = +""
          raw.copy_data("COPY (#{sql} WHERE #{where} #{order}) TO STDOUT") { while (l = raw.get_copy_data) do out << l.force_encoding("UTF-8") end }
          del << k if out.empty?
          out
        end
        [t, { "put" => put, "del" => del }]
      end
    end

    def run(r, now)
      return { "skip" => "the user is not in the copy" } if r["user"] && r["user"].positive? && !(user = User.find_by(id: r["user"]))
      get = %w[GET HEAD].include?(r["method"])
      query = get ? r["params"].to_query : ""
      body = get ? "" : r["params"].to_json
      heads = { "accept" => "application/json", "sec-fetch-site" => "same-origin", "user-agent" => r["ua"].presence || "Mozilla/5.0" }
      heads["content-type"] = "application/json" unless get
      env = heads.to_h { |k, v| [k == "content-type" ? "CONTENT_TYPE" : "HTTP_#{k.upcase.tr("-", "_")}", v] }
      out = nil
      pool = ActiveRecord::Base.connection_pool
      pool.pin_connection!(true) # one transaction, savepoints inside it, after_commit still runs (as Rails' own test cases do)
      refused = Guard.refused
      begin
        s = ActionDispatch::Integration::Session.new(Rails.application)
        s.host! URI(ENV.fetch("SHADOW_ORIGIN", "https://www.example.com")).host
        s.https!
        login_as(user, scope: :user, run_callbacks: false) if user
        travel_to(now, with_usec: true) { s.process(r["method"].downcase.to_sym, query.empty? ? r["path"] : "#{r["path"]}?#{query}", params: get ? nil : body, env: env) }
        res = s.response
        out = { "now_ms" => (now.to_r * 1000).to_i, "viewer" => user&.id, "route" => "#{r["method"]} #{(s.request.route_uri_pattern rescue nil).to_s.sub("(.:format)", "")}",
                "request" => { "method" => r["method"], "path" => r["path"], "query" => query, "headers" => heads, "body" => body },
                "response" => { "status" => res.status, "headers" => res.headers.to_h.transform_keys(&:downcase).slice(*KEEP), "body" => res.body.to_s.dup.force_encoding("UTF-8").scrub },
                "changes" => changes, "refused_calls" => Guard.refused - refused, "jobs" => defined?(Sidekiq) ? Sidekiq::Job.jobs.map { |j| j["class"] }.tally : {} }
      ensure
        pool.unpin_connection! # rolls back
        Warden.test_reset!
        Sidekiq::Job.clear_all if defined?(Sidekiq)
        ActionMailer::Base.deliveries.clear
        Rails.cache.clear
      end
      pin(out["changes"].keys)
      out
    rescue StandardError => e
      { "skip" => "Rails raised #{e.class}" }
    end

    def main
      prepare
      now = Time.at(Rational(((ENV["SHADOW_NOW"] ? Time.iso8601(ENV["SHADOW_NOW"]) : Time.now).to_r * 1000).floor, 1000))
      n, skipped, t0 = 0, Hash.new(0), Process.clock_gettime(Process::CLOCK_MONOTONIC)
      File.open(ENV.fetch("SHADOW_OUT"), "w", 0o600) do |f|
        File.foreach(ENV.fetch("SHADOW_IN")) do |line|
          r = JSON.parse(line)
          out = run(r, now)
          n += 1
          next skipped[out["skip"]] += 1 if out["skip"]
          f.puts(JSON.generate(out.merge(r.slice("id", "times", "statuses"))))
        end
      end
      warn "railsshadow: #{n} requests in #{(Process.clock_gettime(Process::CLOCK_MONOTONIC) - t0).round(1)} s, #{Guard.refused} outgoing connections refused; skipped: #{skipped.empty? ? "none" : skipped.map { |k, v| "#{v} (#{k})" }.join(", ")}"
    end
  end
end

PureShadow.main
