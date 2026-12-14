# Stand-ins for Stripe's API and Postmark's, for tests/billing.sh.  Plain HTTP on one port; each checks what the real
# service would (credentials, API version, form encoding, idempotency keys) with Python's own parsers and hmac.
#   POST /v1/checkout/sessions   needs Bearer sk_test_pure and Stripe-Version; form body read by urllib.parse.  Keys are
#                                remembered: the same key with the same body replays the first answer, with another
#                                body it is an idempotency_error.  The first session made answers 500 after it was made,
#                                as a crash after the commit would, so the client must retry with the same key.
#   GET  /v1/events/ID           an event made by /_complete; 404 resource_missing otherwise
#   POST /email                  needs X-Postmark-Server-Token: pm-test-token; JSON body; gone@example.com is inactive (406)
#   POST /_complete/CS           completes a session: makes the subscription and two events, and delivers webhooks to the
#                                app, signed with the webhook secret (Python's hmac): subscription first, then the checkout,
#                                then the subscription again, then one forged and one replayed from 10 minutes ago
#   GET  /_log                   everything, as JSON
#   python3 tests/billing-fakes.py PORT APP-URL WHSEC
import hashlib, hmac, json, sys, threading, time, urllib.parse, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT, APP, WHSEC = int(sys.argv[1]), sys.argv[2], sys.argv[3]
lock = threading.Lock()
st = {"keys": {}, "sessions": {}, "events": {}, "made": 0, "checkout_calls": 0, "fetches": [], "mails": [], "hooks": [], "errors": [], "requests": []}
T0 = time.time()

def err(kind, msg, status, code=None):
    e = {"type": kind, "message": msg}
    if code: e["code"] = code
    return status, {"error": e}

def sign(body, t=None):
    t = int(time.time()) if t is None else t
    return "t=%d,v1=%s" % (t, hmac.new(WHSEC.encode(), ("%d." % t).encode() + body, hashlib.sha256).hexdigest())

def deliver(ev, sig=None):
    body = json.dumps({"id": ev["id"], "object": "event", "type": ev["type"], "data": ev["data"]}).encode()  # what Stripe POSTs; the app reads only id, type, account
    req = urllib.request.Request(APP + "/stripe/webhook", data=body, method="POST", headers={"stripe-signature": sig or sign(body), "content-type": "application/json"})
    try: status = urllib.request.urlopen(req, timeout=5).status
    except urllib.error.HTTPError as e: status = e.code
    with lock: st["hooks"].append([ev["id"], status])

def event(eid, typ, obj):
    ev = {"id": eid, "object": "event", "api_version": "2025-10-29.clover", "created": int(time.time()), "livemode": False, "type": typ, "data": {"object": obj}}
    with lock: st["events"][eid] = ev
    return ev

def complete(cs):
    s = st["sessions"][cs]
    sub = {"id": "sub_" + cs[3:], "object": "subscription", "customer": "cus_1", "status": "trialing", "cancel_at_period_end": False, "trial_end": int(time.time()) + 14 * 86400,
           "items": {"object": "list", "data": [{"id": "si_1", "object": "subscription_item", "price": {"id": s["price"], "object": "price"}, "quantity": 1, "current_period_end": int(time.time()) + 14 * 86400}]}}
    s.update({"status": "complete", "subscription": sub["id"], "customer": "cus_1"})
    e1 = event("evt_sub_" + cs[3:], "customer.subscription.created", sub)
    e2 = event("evt_cs_" + cs[3:], "checkout.session.completed", s)
    deliver(e1); time.sleep(0.3); deliver(e2); time.sleep(0.3); deliver(e1)
    deliver({"id": "evt_forged", "type": "customer.subscription.deleted", "data": {}}, sig="t=%d,v1=%s" % (int(time.time()), "0" * 64))
    deliver(e1, sig=sign(json.dumps({"id": e1["id"], "object": "event", "type": e1["type"], "data": e1["data"]}).encode(), int(time.time()) - 600))

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def answer(self, status, obj, extra=()):
        b = json.dumps(obj).encode()
        self.send_response(status); self.send_header("content-type", "application/json"); self.send_header("content-length", str(len(b)))
        self.send_header("request-id", "req_%d" % time.time_ns())
        for k, v in extra: self.send_header(k, v)
        self.end_headers(); self.wfile.write(b)
    def stripe_ok(self):
        if self.headers.get("authorization") != "Bearer sk_test_pure": return err("invalid_request_error", "Invalid API Key provided", 401)
        if self.headers.get("stripe-version") != "2025-10-29.clover": return err("invalid_request_error", "bad version", 400)
    def do_GET(self):
        if self.path == "/_log":
            with lock: return self.answer(200, {k: v for k, v in st.items() if k != "keys"})
        if self.path.startswith("/v1/events/"):
            bad = self.stripe_ok()
            if bad: return self.answer(*bad)
            eid = urllib.parse.unquote(self.path[len("/v1/events/"):])
            with lock: st["fetches"].append(eid); ev = st["events"].get(eid)
            if not ev: return self.answer(*err("invalid_request_error", "No such event: '%s'" % eid, 404, "resource_missing"))
            return self.answer(200, ev)
        self.answer(404, {})
    def do_POST(self):
        n = int(self.headers.get("content-length", 0)); body = self.rfile.read(n)
        with lock: st["requests"].append("%.2f POST %s" % (time.time() - T0, self.path))
        if self.path == "/v1/checkout/sessions":
            bad = self.stripe_ok()
            if bad: return self.answer(*bad)
            f = urllib.parse.parse_qs(body.decode(), keep_blank_values=True, strict_parsing=True)
            key = self.headers.get("idempotency-key", "")
            with lock:
                st["checkout_calls"] += 1
                if key in st["keys"]:
                    first, ans = st["keys"][key]
                    if first != body: return self.answer(*err("idempotency_error", "Keys for idempotent requests can only be used with the same parameters they were first used with.", 400))
                    return self.answer(200, ans, [("idempotent-replayed", "true")])
                need = ["mode", "line_items[0][price]", "line_items[0][quantity]", "success_url", "cancel_url", "client_reference_id", "metadata[gym_id]"]
                miss = [k for k in need if k not in f]
                if miss: st["errors"].append("missing " + miss[0]); return self.answer(*err("invalid_request_error", "Missing required param: " + miss[0], 400, "parameter_missing"))
                st["made"] += 1; cs = "cs_test_%d" % st["made"]
                s = {"id": cs, "object": "checkout.session", "url": "https://checkout.stripe.test/c/pay/" + cs, "mode": f["mode"][0], "status": "open", "payment_status": "unpaid",
                     "client_reference_id": f["client_reference_id"][0], "metadata": {"gym_id": f["metadata[gym_id]"][0]}, "price": f["line_items[0][price]"][0],
                     "trial_days": f.get("subscription_data[trial_period_days]", ["0"])[0], "expires_at": int(time.time()) + 86400, "customer": None, "subscription": None}
                st["sessions"][cs] = s; st["keys"][key] = (body, s)
                if st["made"] == 1: return self.answer(500, {"error": {"type": "api_error", "message": "An unknown error occurred"}})
            return self.answer(200, s)
        if self.path.startswith("/_complete/"):
            threading.Thread(target=complete, args=(self.path[len("/_complete/"):],)).start()
            return self.answer(202, {})
        if self.path == "/email":
            if self.headers.get("x-postmark-server-token") != "pm-test-token": return self.answer(401, {"ErrorCode": 10, "Message": "Bad or missing Server API token."})
            m = json.loads(body)
            if m["To"] == "gone@example.com": return self.answer(422, {"ErrorCode": 406, "Message": "You tried to send to recipient(s) that have been marked as inactive.", "To": m["To"]})
            with lock: st["mails"].append(m); mid = "pm-%d" % len(st["mails"])
            return self.answer(200, {"To": m["To"], "SubmittedAt": time.strftime("%Y-%m-%dT%H:%M:%SZ"), "MessageID": mid, "ErrorCode": 0, "Message": "OK"})
        self.answer(404, {})

class S(ThreadingHTTPServer): daemon_threads = True
S(("127.0.0.1", PORT), H).serve_forever()
