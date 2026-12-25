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
# Work that leaves the request is kept too, as "effects": the Sidekiq jobs it queued ({job, args, in: seconds from now})
# and the mail it sent or queued ({mail: "Mailer#action", args, message}), each message rendered at that moment.  And
# outside a request (job, mailer and service specs) the outermost Sidekiq perform and each mail become traces of their
# own: "job": {class, args} or "mail": {mailer, action, args}, with the clock, the rows and the effects (tools/replaywork.py).
require "json"
require "fileutils"
require "active_support/testing/time_helpers"

module PureRecord
  # under parallel_tests each process writes its own subdirectory (TEST_ENV_NUMBER is "" for the first, then 2, 3, ...)
  DIR = ENV.key?("TEST_ENV_NUMBER") ? File.join(ENV.fetch("RECORD_DIR", "traces"), "p#{ENV["TEST_ENV_NUMBER"].then { |n| n.empty? ? "1" : n }}") : ENV.fetch("RECORD_DIR", "traces")
  COPIES = File.read(ENV.fetch("RECORD_SQL")).scan(/^\\copy \((SELECT .*? FROM "([^"]+)" ORDER BY [^)]*)\) TO/).map { |sql, t| [t, sql] }
  HEADERS = %w[CONTENT_TYPE HTTP_ORIGIN HTTP_SEC_FETCH_SITE HTTP_ACCEPT HTTP_ACCEPT_LANGUAGE HTTP_X_CRUX_CLIENT HTTP_IDEMPOTENCY_KEY HTTP_COOKIE
               HTTP_X_CLIENT_TIME HTTP_X_CLIENT_NOW HTTP_X_CLIENT_USER_ID HTTP_REFERER HTTP_USER_AGENT HTTP_X_FORWARDED_FOR HTTP_CF_CONNECTING_IP HTTP_IF_NONE_MATCH HTTP_AUTHORIZATION HTTP_X_CRUX_RENDERER_TOKEN HTTP_STRIPE_SIGNATURE HTTP_X_PATREON_SIGNATURE HTTP_WEBHOOK_SIGNATURE HTTP_X_CRUX_AUTOPILOT_TOKEN]
  KEEP = %w[content-type location cache-control set-cookie]
  @n = 0
  @calls = nil
  class << self
    attr_accessor :n, :calls, :effects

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
        elsif defined?(Data) && v.is_a?(Data) then val(v.to_h, depth + 1)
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

    # RECORD_FILES: directories (comma-separated) whose files are part of the state, as the app's local file storage under test;
    # what they hold before the request goes into the trace, { path under the directory => base64 }, files of at most 64 KB
    def files
      ENV["RECORD_FILES"].to_s.split(",").flat_map { |dir|
        Dir.glob("**/*", base: dir).filter_map { |f| p = File.join(dir, f); [f, [File.binread(p)].pack("m0")] if File.file?(p) && File.size(p) <= 65_536 }
      }.to_h
    end

    # a spec that froze or moved the clock itself keeps it (travel_to does not nest)
    def stubbed? = Time.singleton_methods.any? { |m| m.to_s.start_with?("__simple_stub__now") }

    def record(session, spec)
      pin_sequences
      pre, kept = snapshot, files
      self.calls, self.effects = [], []
      if stubbed?
        now_ms = (Time.now.to_r * 1000).floor
        status = yield
      else
        now = Time.at(Rational((Time.now.to_r * 1000).floor, 1000))
        now_ms = (now.to_r * 1000).to_i
        status = travel_to(now, with_usec: true) { yield }
      end
      made, self.calls = calls, nil
      work, self.effects = effects, nil
      req, res = session.request, session.response
      warden = req.env["warden"]
      viewer = warden&.user(scope: :user, run_callbacks: false)&.id
      body = (req.env["RAW_POST_DATA"] || (req.body.rewind; req.body.read) rescue "").to_s.b
      # a body that is not UTF-8 (an image upload) is kept as base64 (request.body_base64)
      text = body.dup.force_encoding("UTF-8")
      b64 = !text.valid_encoding?
      FileUtils.mkdir_p(DIR)
      self.n += 1
      File.write(File.join(DIR, format("%05d.json", n)), JSON.pretty_generate({
        spec: spec, now_ms: now_ms, viewer: viewer,
        route: "#{req.request_method} #{(req.route_uri_pattern rescue nil).to_s.sub("(.:format)", "")}",
        action: req.path_parameters.values_at(:controller, :action).compact.join("#"),
        request: { method: req.request_method, path: req.path, query: req.query_string,
                   headers: HEADERS.filter_map { |h| v = req.env[h]; [h.sub(/^HTTP_/, "").downcase.tr("_", "-"), v] if v }.to_h,
                   body: b64 ? "" : text, body_base64: (b64 ? [body].pack("m0") : nil) }.compact,
        response: { status: res.status, headers: res.headers.to_h.select { |k, _| KEEP.include?(k.downcase) }.transform_keys(&:downcase),
                    body: res.body.to_s.dup.force_encoding("UTF-8").then { |t| t.valid_encoding? ? t : t.scrub } },
        calls: made, files: kept, effects: work, pre: pre, post: snapshot }))
      status
    end

    def spec_name = RSpec.current_example&.then { |e| "#{e.metadata[:location]} #{e.full_description}" }
    def write(h)
      FileUtils.mkdir_p(DIR)
      self.n += 1
      File.write(File.join(DIR, format("%05d.json", n)), JSON.pretty_generate(h))
    end

    # yields at a whole millisecond, frozen unless the spec froze the clock itself; the block gets the time in ms
    def at_ms
      return yield((Time.now.to_r * 1000).floor) if stubbed?
      ms = (Time.now.to_r * 1000).floor
      travel_to(Time.at(Rational(ms, 1000)), with_usec: true) { yield(ms) }
    end

    # the outermost perform of a Sidekiq job, called by a spec
    def record_job(job, args)
      return yield if effects || @quiet || RSpec.current_example.nil?
      pin_sequences
      pre, raised = snapshot, nil
      self.calls, self.effects = [], []
      at_ms do |ms|
        begin
          r = yield
        rescue StandardError => e
          raised = e
        end
        made, work, self.calls, self.effects = calls, effects, nil, nil
        write(spec: spec_name, now_ms: ms, job: { class: job.class.name, args: val(args) }, locale: I18n.locale.to_s,
              raise: raised && { class: raised.class.name, message: raised.message.to_s }, calls: made, effects: work, pre: pre, post: snapshot)
        raise raised if raised
        r
      end
    ensure
      self.calls = self.effects = nil unless @quiet || pre.nil?
    end

    # a MessageDelivery is a Delegator: its instance variables are read past the delegation
    def ivar(o, v) = Kernel.instance_method(:instance_variable_get).bind_call(o, v)
    def ivar!(o, v, x) = Kernel.instance_method(:instance_variable_set).bind_call(o, v, x)
    # what an ActionMailer::MessageDelivery renders, without disturbing it: a copy is processed
    def render(d)
      copy = Class.instance_method(:allocate).bind_call(Kernel.instance_method(:class).bind_call(d))
      Kernel.instance_method(:instance_variables).bind_call(d).each { |v| ivar!(copy, v, ivar(d, v)) }
      %i[@processed_mailer @mail_message].each { |v| ivar!(copy, v, nil) }
      quiet = @quiet
      @quiet = true
      kept, self.calls = calls, nil
      m = copy.message
      return nil if m.nil? || m.is_a?(ActionMailer::Base::NullMail)
      part = ->(p) { p&.decoded&.dup&.force_encoding("UTF-8")&.scrub }
      html = m.html_part || (m.mime_type == "text/html" ? m : nil)
      text = m.text_part || (m.mime_type == "text/plain" || m.mime_type.nil? ? m : nil)
      { to: Array(m.to), from: m[:from]&.decoded, reply_to: Array(m.reply_to), subject: m.subject.to_s,
        tag: (m.tag.to_s if m.respond_to?(:tag)), stream: (m.message_stream.to_s if m.respond_to?(:message_stream)), track_opens: m.header["TRACK-OPENS"]&.value,
        metadata: (m.metadata.to_h if m.respond_to?(:metadata)), unsubscribe: m.header["List-Unsubscribe"]&.decoded,
        delivers: m.perform_deliveries != false, attachments: m.attachments.map(&:filename), html: part.(html), text: part.(text) }
    rescue StandardError => e
      { error: "#{e.class}: #{e.message}"[0, 400] }
    ensure
      @quiet, self.calls = quiet, kept
    end

    def mail_entry(d, how, opts)
      cls, action, args, params = %i[@mailer_class @action @args @params].map { |v| ivar(d, v) }
      { mail: "#{cls.name}##{action}", args: val(args.to_a), params: val(params.to_h), how: how,
        in: opts[:wait]&.to_i || (opts[:wait_until] && (opts[:wait_until].to_time - Time.current).round) || 0, locale: I18n.locale.to_s }
    end

    # a mail sent or queued: an effect of the request or job being recorded, else a trace of its own (once per delivery)
    def note_mail(d, how, opts = {})
      return if @quiet || RSpec.current_example.nil? || ivar(d, :@pure_recorded)
      if effects
        effects << mail_entry(d, how, opts).merge(message: render(d))
      else
        ivar!(d, :@pure_recorded, true)
        rows = snapshot
        at_ms { |ms| write(spec: spec_name, now_ms: ms, mail: mail_entry(d, how, opts), message: render(d), pre: rows, post: rows) }
      end
    rescue StandardError => e
      warn "railsrecord: mail: #{e.class}: #{e.message}"
    end

    def note_jobs(payloads)
      return unless effects && !@quiet
      payloads.each { |p| effects << { job: p["class"].to_s, args: val(p["args"]), in: p["at"] ? (p["at"] - Time.now.to_f).round : 0 } }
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

# Sidekiq jobs: queued (every push ends in raw_push, the testing fake's too) and performed by a spec
module PureRecord
  module Push
    def raw_push(payloads)
      PureRecord.note_jobs(payloads)
      super
    end
  end
  module Perform
    def perform(*args, **kw, &block) = PureRecord.record_job(self, kw.empty? ? args : args + [kw]) { super }
  end
  module JobIncluded
    def included(base)
      super
      base.prepend(Perform)
    end
  end
  # deliver_* of a mail, and in mailer specs the first look at its message.  The deliver methods are redefined in place,
  # not prepended: a spec may stub them with allow_any_instance_of, which refuses a prepended method
  module Delivery
    def self.prepended(base)
      %i[deliver_now deliver_now!].each { |m| was = base.instance_method(m); base.define_method(m) { |*a| PureRecord.note_mail(self, "now"); was.bind_call(self, *a) } }
      %i[deliver_later deliver_later!].each { |m| was = base.instance_method(m); base.define_method(m) { |options = {}| PureRecord.note_mail(self, "later", options); was.bind_call(self, options) } }
    end
    def message
      PureRecord.note_mail(self, "message") unless PureRecord.effects
      super
    end
    def __getobj__
      PureRecord.note_mail(self, "message") unless PureRecord.effects
      super
    end
  end
end
begin
  require "sidekiq"
rescue LoadError # an app without Sidekiq
end
if defined?(Sidekiq::Job)
  RSpec.configure { |c| c.before(:suite) { Sidekiq::Client.prepend(PureRecord::Push) } } # by then sidekiq/testing has prepended its own raw_push, which never calls super
  Sidekiq::Job.singleton_class.prepend(PureRecord::JobIncluded)
end
ActiveSupport.on_load(:action_mailer) { ActionMailer::MessageDelivery.prepend(PureRecord::Delivery) }

ActionDispatch::Integration::Session.prepend(PureRecord::Session)
require "rspec/mocks"
RSpec::Mocks::MethodDouble.prepend(PureRecord::StubCalls)
