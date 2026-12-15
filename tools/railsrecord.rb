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
# Outside calls the spec stubs (allow(Stripe::Event).to receive(:retrieve) ..., a stubbed Cloudflare upload) are kept in
# order as "calls": the receiver, the method, the arguments and what the stub answered or raised, so the replay can give
# the port's own outgoing calls the same answers.  Stripe objects are written as their hashes, a double by its name and identity (ref).
require "json"
require "fileutils"
require "active_support/testing/time_helpers"

module PureRecord
  # under parallel_tests each process writes its own subdirectory (TEST_ENV_NUMBER is "" for the first, then 2, 3, ...)
  DIR = ENV.key?("TEST_ENV_NUMBER") ? File.join(ENV.fetch("RECORD_DIR", "traces"), "p#{ENV["TEST_ENV_NUMBER"].then { |n| n.empty? ? "1" : n }}") : ENV.fetch("RECORD_DIR", "traces")
  COPIES = File.read(ENV.fetch("RECORD_SQL")).scan(/^\\copy \((SELECT .*? FROM "([^"]+)" ORDER BY [^)]*)\) TO/).map { |sql, t| [t, sql] }
  HEADERS = %w[CONTENT_TYPE HTTP_ORIGIN HTTP_SEC_FETCH_SITE HTTP_ACCEPT HTTP_ACCEPT_LANGUAGE HTTP_X_CRUX_CLIENT HTTP_IDEMPOTENCY_KEY HTTP_COOKIE
               HTTP_X_CLIENT_TIME HTTP_X_CLIENT_NOW HTTP_X_CLIENT_USER_ID HTTP_REFERER HTTP_USER_AGENT HTTP_X_FORWARDED_FOR HTTP_CF_CONNECTING_IP HTTP_IF_NONE_MATCH HTTP_AUTHORIZATION HTTP_X_CRUX_RENDERER_TOKEN HTTP_STRIPE_SIGNATURE]
  KEEP = %w[content-type location cache-control set-cookie]
  @n = 0
  @calls = nil
  class << self
    attr_accessor :n, :calls

    def double?(v) = defined?(RSpec::Mocks::TestDouble) && v.is_a?(RSpec::Mocks::TestDouble)
    # a double is named by its identity, so replay can put together what its stubbed methods answered (tools/replay.py)
    def who(obj) = obj.is_a?(Module) ? obj.name.to_s : double?(obj) ? "double:#{obj.object_id}" : "#<#{obj.class.name}>"
    def skip?(obj) = obj.equal?(ENV) || obj.equal?(Time) || (obj.is_a?(Module) && obj.name.to_s.start_with?("Rails", "RSpec"))

    # a JSON-able value: Stripe objects as their hashes, doubles by name, HTTP responses as status and body, anything else by its class and inspect
    def val(v, depth = 0)
      return "..." if depth > 12
      case v
      when nil, true, false, Integer, Float then v
      when String then (t = v.dup.force_encoding("UTF-8")).valid_encoding? ? t : { "base64" => [v].pack("m0") } # binary (image bytes)
      when Symbol then v.to_s
      when Array then v.map { |x| val(x, depth + 1) }
      when Hash then v.to_h { |k, x| [k.to_s, val(x, depth + 1)] }
      when Time, Date then v.iso8601
      else
        if defined?(Stripe::StripeObject) && v.is_a?(Stripe::StripeObject) then val(v.to_hash, depth + 1)
        elsif double?(v) then { "double" => v.instance_variable_get(:@name).to_s, "ref" => v.object_id }
        elsif defined?(ActiveRecord::Base) && v.is_a?(ActiveRecord::Base) then { "record" => v.class.name, "id" => v.id }
        elsif defined?(Net::HTTPResponse) && v.is_a?(Net::HTTPResponse) then { "http_status" => v.code.to_i, "body" => val(v.body.to_s, depth + 1) } # an HTTP-level stub (e.g. Stripe::ConnectionManager#execute_request)
        else { "object" => v.class.name, "inspect" => v.inspect.to_s[0, 200] }
        end
      end
    end

    def note_call(obj, name, args)
      return yield unless calls && !skip?(obj)
      entry = { "to" => who(obj), "method" => name.to_s, "args" => val(args) }
      begin
        r = yield
        entry["result"] = val(r)
        r
      rescue Exception => e # rubocop:disable Lint/RescueException
        entry["raise"] = { "class" => e.class.name, "message" => e.message.to_s }
        raise
      ensure
        calls << entry
      end
    end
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
      self.calls = []
      if stubbed?
        now_ms = (Time.now.to_r * 1000).floor
        status = yield
      else
        now = Time.at(Rational((Time.now.to_r * 1000).floor, 1000))
        now_ms = (now.to_r * 1000).to_i
        status = travel_to(now, with_usec: true) { yield }
      end
      made, self.calls = calls, nil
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
        calls: made, pre: pre, post: snapshot))
      status
    end
  end

  module Session
    def process(method, path, **kw)
      spec = RSpec.current_example&.then { |e| "#{e.metadata[:location]} #{e.full_description}" }
      PureRecord.record(self, spec) { super }
    end
  end

  # every call of a stubbed method passes through MethodDouble#proxy_method_invoked (VerifyingMethodDouble overrides it
  # and calls super, so prepending to MethodDouble alone records each call once)
  module StubCalls
    def proxy_method_invoked(obj, *args, &block)
      PureRecord.note_call(obj, method_name, args) { super }
    end
    ruby2_keywords :proxy_method_invoked
  end
end

ActionDispatch::Integration::Session.prepend(PureRecord::Session)
require "rspec/mocks"
RSpec::Mocks::MethodDouble.prepend(PureRecord::StubCalls)
