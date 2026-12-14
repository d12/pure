# Records what a Rails app's own test suite pins down, as exchanges a port can be replayed against (docs/parity.md).
#
#   PARITY_OUT=/tmp/corpus CI=1 bundle exec rspec -r /path/to/pure/tools/parity/record.rb spec/requests
#
# For every request an integration or request spec makes, one JSON line in PARITY_OUT/<spec file>.jsonl:
#   example   the spec's file:line and full description; seq: the request's number within the example
#   route     controller#action from the app's own routes (or null), so coverage is counted per route
#   now       Time.current when the request started (specs that travel in time are replayed at the same instant)
#   viewer    the signed-in user's id before and after (Warden's :user scope), or null
#   request   method, path, query, the headers a client sets (not Rack's own), body (base64 when not UTF-8)
#   response  status, headers, body (base64 when not UTF-8)
#   before    every non-empty table as Postgres COPY text with its column names, read inside the spec's transaction
#   after     the tables whose rows the request changed, the same way ([] for a table it emptied)
#   calls     outgoing HTTP the request made through WebMock's stubs (method, uri, body, status, response body)
#   jobs      Sidekiq jobs it enqueued (class, args, queue, at); mails: deliveries (to, from, subject, parts)
# Nothing here changes the app or its specs; the file is loaded from outside the app's repository.
require "json"
require "base64"
require "fileutils"

module ParityRecorder
  SKIP_TABLES = %w[schema_migrations ar_internal_metadata].freeze
  CLIENT_HEADERS = /\A(HTTP_|CONTENT_TYPE\z|CONTENT_LENGTH\z)/
  @seq = Hash.new(0)
  @calls = []

  class << self
    attr_reader :calls

    def out_dir = ENV.fetch("PARITY_OUT")

    def text(s)
      s = s.to_s.b
      u = s.dup.force_encoding("UTF-8")
      u.valid_encoding? ? { "text" => u } : { "base64" => Base64.strict_encode64(s) }
    end

    def conn = ActiveRecord::Base.connection

    def tables = @tables ||= conn.tables.sort - SKIP_TABLES

    def nonempty
      sql = tables.map { |t| "SELECT #{conn.quote(t)} AS t WHERE EXISTS (SELECT 1 FROM #{conn.quote_table_name(t)})" }.join(" UNION ALL ")
      conn.select_values(sql)
    end

    def copy(table)
      raw = conn.raw_connection
      cols = conn.columns(table).map(&:name)
      order = (cols.include?("id") ? %w[id] : cols).map { |c| conn.quote_column_name(c) }.join(", ")
      out = +""
      raw.copy_data("COPY (SELECT * FROM #{conn.quote_table_name(table)} ORDER BY #{order}) TO STDOUT") do
        while (row = raw.get_copy_data)
          out << row.force_encoding("UTF-8")
        end
      end
      { "columns" => cols, "copy" => out }
    end

    def snapshot
      conn.execute("SET DateStyle TO ISO; SET TimeZone TO 'UTC'; SET bytea_output TO hex; SET extra_float_digits TO 1")
      nonempty.to_h { |t| [t, copy(t)] }
    end

    def jobs
      return [] unless defined?(Sidekiq::Queues)
      Sidekiq::Queues.jobs_by_queue.values.flatten.map { |j| j.slice("jid", "class", "args", "queue", "at") }
    end

    def mails
      return [] unless defined?(ActionMailer::Base)
      ActionMailer::Base.deliveries.map do |m|
        { "to" => m.to, "from" => m.from, "subject" => m.subject.to_s,
          "parts" => (m.parts.empty? ? [m] : m.parts).map { |p| { "type" => p.mime_type.to_s, "body" => p.body.decoded.to_s.force_encoding("UTF-8").scrub } } }
      end
    end

    def viewer(env)
      w = env["warden"]
      w && w.user(:user)&.id
    rescue StandardError
      nil
    end

    def route(env)
      r = Rails.application.routes.recognize_path(env["PATH_INFO"], method: env["REQUEST_METHOD"])
      "#{r[:controller]}##{r[:action]}"
    rescue StandardError
      nil
    end

    def record(env)
      ex = defined?(RSpec) && RSpec.current_example
      return yield unless ex && ENV["PARITY_OUT"]
      req_body = env["rack.input"]&.read.to_s
      env["rack.input"]&.rewind
      before = snapshot
      jobs0 = jobs.map { |j| j["jid"] }; mails0 = mails.size; @calls = []
      started = Time.current
      v0 = viewer(env)
      status, headers, body = yield
      chunks = []
      body.each { |c| chunks << c }
      body.close if body.respond_to?(:close)
      after = snapshot
      changed = (before.keys | after.keys).filter_map { |t| [t, after[t] || { "columns" => [], "copy" => "" }] if before[t] != after[t] }.to_h
      key = ex.metadata[:rerun_file_path] || ex.file_path
      @seq[ex.id] += 1
      line = {
        "example" => { "id" => ex.id, "location" => ex.location, "description" => ex.full_description },
        "seq" => @seq[ex.id], "route" => route(env), "now" => started.utc.iso8601(6),
        "viewer" => { "before" => v0, "after" => viewer(env) },
        "request" => { "method" => env["REQUEST_METHOD"], "path" => env["PATH_INFO"], "query" => env["QUERY_STRING"].to_s,
                       "headers" => env.select { |k, _| k.match?(CLIENT_HEADERS) }.transform_values(&:to_s) }.merge(text(req_body)),
        "response" => { "status" => status.to_i, "headers" => headers.to_h.transform_values(&:to_s) }.merge(text(chunks.join)),
        "before" => before, "after" => changed, "calls" => @calls,
        "jobs" => jobs.reject { |j| jobs0.include?(j["jid"]) }, "mails" => mails.drop(mails0)
      }
      path = File.join(out_dir, key.sub(%r{\A\./}, "").gsub("/", "__") + ".jsonl")
      FileUtils.mkdir_p(out_dir)
      File.open(path, "a") { |f| f.puts(JSON.generate(line)) }
      [status, headers, chunks]
    end
  end

  module Hook
    def call(env) = ParityRecorder.record(env) { super }
  end
end

RSpec.configure do |config|
  config.before(:suite) do
    Rails.application.singleton_class.prepend(ParityRecorder::Hook)
    if defined?(WebMock)
      WebMock.after_request do |req, resp|
        ParityRecorder.calls << { "method" => req.method.to_s.upcase, "uri" => req.uri.to_s, "body" => req.body.to_s.force_encoding("UTF-8").scrub,
                                  "status" => resp.status&.first.to_i, "response" => resp.body.to_s.force_encoding("UTF-8").scrub }
      end
    end
  end
end
