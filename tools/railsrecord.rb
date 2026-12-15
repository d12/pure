# Records a Rails app's request specs as traces for tools/replay.py (docs/porting-equivalence.md).
#
#   RECORD_DIR=traces RECORD_SQL=path/to/schema.sh bundle exec rspec -r /path/to/pure/tools/railsrecord.rb spec/requests/...
#   RECORD_DIR=traces RECORD_SQL=... bundle exec parallel_rspec -n 4 -o '-r /path/to/pure/tools/railsrecord.rb' spec/requests  (traces/p1, p2, ...)
#
# Every request a spec makes through ActionDispatch::Integration (get/post/... in request specs) becomes one JSON file:
# the rows of the tables RECORD_SQL exports (the \copy lines tools/railsschema.py writes, so the columns are in the
# order the Pure row functions read them) before and after the request, the request as the app received it, the
# signed-in user, the clock, and the response.  Nothing in the app changes: the spec's own transaction is read through
# its own connection.  Two things are pinned so the Pure side can reproduce them:
#   - the clock: the request runs at a whole millisecond, frozen (unless the spec froze it already);
#   - ids: each table's sequence is set to its highest id, so a new row gets max+1, as T.next-id does.
require "json"
require "fileutils"
require "active_support/testing/time_helpers"

module PureRecord
  # under parallel_tests each process writes its own subdirectory (TEST_ENV_NUMBER is "" for the first, then 2, 3, ...)
  DIR = ENV.key?("TEST_ENV_NUMBER") ? File.join(ENV.fetch("RECORD_DIR", "traces"), "p#{ENV["TEST_ENV_NUMBER"].then { |n| n.empty? ? "1" : n }}") : ENV.fetch("RECORD_DIR", "traces")
  COPIES = File.read(ENV.fetch("RECORD_SQL")).scan(/^\\copy \((SELECT .*? FROM "([^"]+)" ORDER BY [^)]*)\) TO/).map { |sql, t| [t, sql] }
  HEADERS = %w[CONTENT_TYPE HTTP_ORIGIN HTTP_SEC_FETCH_SITE HTTP_ACCEPT HTTP_ACCEPT_LANGUAGE HTTP_X_CRUX_CLIENT HTTP_IDEMPOTENCY_KEY HTTP_COOKIE
               HTTP_X_CLIENT_TIME HTTP_X_CLIENT_NOW HTTP_X_CLIENT_USER_ID HTTP_REFERER HTTP_USER_AGENT HTTP_X_FORWARDED_FOR HTTP_CF_CONNECTING_IP HTTP_IF_NONE_MATCH HTTP_AUTHORIZATION HTTP_X_CRUX_RENDERER_TOKEN]
  KEEP = %w[content-type location cache-control set-cookie]
  @n = 0
  class << self
    attr_accessor :n
    include ActiveSupport::Testing::TimeHelpers

    def conn = ActiveRecord::Base.connection

    def snapshot
      raw = conn.raw_connection
      raw.exec("SET DateStyle TO ISO; SET TimeZone TO 'UTC'; SET bytea_output TO hex; SET extra_float_digits TO 1")
      COPIES.to_h do |t, sql|
        out = +""
        raw.copy_data("COPY (#{sql}) TO STDOUT") { while (row = raw.get_copy_data) do out << row.force_encoding("UTF-8") end }
        [t, out]
      end
    end

    def pin_sequences
      COPIES.each do |t, sql|
        next unless sql.start_with?('SELECT "id"')
        seq = conn.select_value("SELECT pg_get_serial_sequence(#{conn.quote(t)}, 'id')")
        next unless seq
        max = conn.select_value("SELECT max(id) FROM #{conn.quote_table_name(t)}").to_i
        conn.execute(max < 1 ? "SELECT setval(#{conn.quote(seq)}, 1, false)" : "SELECT setval(#{conn.quote(seq)}, #{max})")
      end
    end

    # a spec that froze or moved the clock itself keeps it (travel_to does not nest)
    def stubbed? = Time.singleton_methods.any? { |m| m.to_s.start_with?("__simple_stub__now") }

    def record(session, spec)
      pin_sequences
      pre = snapshot
      if stubbed?
        now_ms = (Time.now.to_r * 1000).floor
        status = yield
      else
        now = Time.at(Rational((Time.now.to_r * 1000).floor, 1000))
        now_ms = (now.to_r * 1000).to_i
        status = travel_to(now, with_usec: true) { yield }
      end
      req, res = session.request, session.response
      warden = req.env["warden"]
      viewer = warden&.user(scope: :user, run_callbacks: false)&.id
      body = (req.env["RAW_POST_DATA"] || (req.body.rewind; req.body.read) rescue "").to_s.b
      # a body that is not UTF-8 (an image upload) is kept as base64 (request.body_base64)
      text = body.dup.force_encoding("UTF-8")
      b64 = !text.valid_encoding?
      FileUtils.mkdir_p(DIR)
      self.n += 1
      File.write(File.join(DIR, format("%05d.json", n)), JSON.pretty_generate(
        spec: spec, now_ms: now_ms, viewer: viewer,
        route: "#{req.request_method} #{(req.route_uri_pattern rescue nil).to_s.sub("(.:format)", "")}",
        action: req.path_parameters.values_at(:controller, :action).compact.join("#"),
        request: { method: req.request_method, path: req.path, query: req.query_string,
                   headers: HEADERS.filter_map { |h| v = req.env[h]; [h.sub(/^HTTP_/, "").downcase.tr("_", "-"), v] if v }.to_h,
                   body: b64 ? "" : text, body_base64: (b64 ? [body].pack("m0") : nil) }.compact,
        response: { status: res.status, headers: res.headers.to_h.select { |k, _| KEEP.include?(k.downcase) }.transform_keys(&:downcase),
                    body: res.body.to_s.dup.force_encoding("UTF-8").then { |t| t.valid_encoding? ? t : t.scrub } },
        pre: pre, post: snapshot))
      status
    end
  end

  module Session
    def process(method, path, **kw)
      spec = RSpec.current_example&.then { |e| "#{e.metadata[:location]} #{e.full_description}" }
      PureRecord.record(self, spec) { super }
    end
  end
end

ActionDispatch::Integration::Session.prepend(PureRecord::Session)
