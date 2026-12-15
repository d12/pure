import json, os, subprocess, sys, tempfile, time, http.client, signal, threading
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = 18765
data = tempfile.mkdtemp()
env = dict(os.environ, PORT=str(PORT), DATA_DIR=data, ADMIN_TOKEN="admintok")
def start():
    p = subprocess.Popen([ROOT + "/run"], env=env, cwd="/")
    for _ in range(100):
        try:
            http.client.HTTPConnection("127.0.0.1", PORT).request("GET", "/me"); return p
        except Exception: time.sleep(0.05)
    return p
def req(m, path, body=None, tok=None, h=None, raw=None):
    c = http.client.HTTPConnection("127.0.0.1", PORT)
    hd = dict(h or {})
    if tok: hd["Authorization"] = "Bearer " + tok
    b = raw if raw is not None else (json.dumps(body) if body is not None else None)
    c.request(m, path, body=b, headers=hd)
    r = c.getresponse(); d = r.read()
    return r.status, json.loads(d) if d else None, dict(r.getheaders())
fails = 0
def check(name, got, exp):
    global fails
    if got != exp: fails += 1; print("FAIL", name, "got", got, "exp", exp)
p = start()
A = "admintok"
s, u1, _ = req("POST", "/users", {"name": "  alice \n"}); check("user", (s, u1["id"], u1["name"]), (201, 1, "alice"))
s, u2, _ = req("POST", "/users", {"name": "bob"}); s, u3, _ = req("POST", "/users", {"name": "carol"})
t1, t2, t3 = u1["token"], u2["token"], u3["token"]
check("me", req("GET", "/me", tok=t1)[:2], (200, {"id": 1, "name": "alice"}))
check("me admin", req("GET", "/me", tok=A)[:2], (200, {"id": 0, "name": "admin"}))
check("unauth", req("GET", "/me", tok="nope")[1]["error"]["code"], "unauthorized")
check("404", req("GET", "/rooms/01", tok=A)[0], 404)
check("405", req("DELETE", "/rooms", tok=A)[0], 405)
check("trailing", req("GET", "/rooms/", tok=A)[0], 404)
room = {"name": "R1", "tz": "+02:00", "open": "08:00", "close": "18:00", "days": ["tue", "mon"]}
s, r, _ = req("POST", "/rooms", room, tok=A); check("room", (s, r["days"]), (201, ["mon", "tue"]))
check("room forbidden", req("POST", "/rooms", room, tok=t1)[0], 403)
check("room dup", req("POST", "/rooms", dict(room, name="r1"), tok=A)[1]["error"]["code"], "conflict")
check("room bad close", req("POST", "/rooms", dict(room, name="x", close="08:00"), tok=A)[1]["error"].get("field"), "close")
check("room extra", req("POST", "/rooms", dict(room, name="x", zz=1, aa=2), tok=A)[1]["error"].get("field"), "aa")
check("room missing", req("POST", "/rooms", {"name": "x"}, tok=A)[1]["error"].get("field"), "tz")
check("room tz", req("POST", "/rooms", dict(room, name="x", tz="+14:15"), tok=A)[1]["error"].get("field"), "tz")
check("patch room", req("PATCH", "/rooms/1", {"open": "18:00"}, tok=A)[1]["error"].get("field"), "close")
check("patch room 404", req("PATCH", "/rooms/9", {}, tok=A)[0], 404)
check("patch room 403", req("PATCH", "/rooms/9", {}, tok=t1)[0], 403)
NOW = {"X-Now": "2025-03-01T00:00:00Z"}
def bk(tok, s_, e_, **kw):
    return req("POST", "/bookings", dict(room_id=1, start=s_, end=e_, **kw), tok=tok, h=NOW)
s, b, h = bk(t1, "2025-03-03T06:00:00Z", "2025-03-03T07:00:00Z")
check("create", (s, b["status"], h.get("ETag"), h.get("Location")), (201, "confirmed", '"1"', "/bookings/1"))
check("outside", bk(t1, "2025-03-03T05:45:00Z", "2025-03-03T06:15:00Z")[1]["error"]["code"], "slot_invalid")
check("conflict", bk(t2, "2025-03-03T06:30:00Z", "2025-03-03T07:30:00Z")[1]["error"]["code"], "conflict")
s, b2, _ = bk(t2, "2025-03-03T06:00:00Z", "2025-03-03T07:00:00Z", waitlist=True); check("wl", b2["status"], "waitlisted")
s, b3, _ = bk(t3, "2025-03-03T06:30:00Z", "2025-03-03T07:30:00Z", waitlist=True); check("wl3", b3["status"], "waitlisted")
check("admin create", bk(A, "2025-03-03T09:00:00Z", "2025-03-03T10:00:00Z")[0], 403)
check("other 404", req("GET", "/bookings/1", tok=t2)[0], 404)
check("ifmatch", req("POST", "/bookings/1/cancel", tok=t1, h={"If-Match": '"5"'})[0], 412)
s, c, h = req("POST", "/bookings/1/cancel", tok=t1, h={"If-Match": '"1"', **NOW}); check("cancel", (s, c["status"], c["version"], h["ETag"]), (200, "cancelled", 2, '"2"'))
check("promo2", req("GET", "/bookings/2", tok=t2)[1]["status"], "confirmed")
check("promo3", req("GET", "/bookings/3", tok=t3)[1]["status"], "waitlisted")
check("avail", req("GET", "/rooms/1/availability?date=2025-03-03", tok=t1)[1],
      {"date": "2025-03-03", "free": [{"start": "2025-03-03T07:00:00Z", "end": "2025-03-03T16:00:00Z"}]})
check("avail closed", req("GET", "/rooms/1/availability?date=2025-03-05", tok=t1)[1]["free"], [])
check("avail bad", req("GET", "/rooms/1/availability?date=2025-02-30", tok=t1)[1]["error"]["field"], "date")
# quota
for i in range(3):
    s, _, _ = bk(t1, "2025-03-04T0%d:00:00Z" % (6 + i), "2025-03-04T0%d:00:00Z" % (7 + i)); check("q%d" % i, s, 201)
check("quota", bk(t1, "2025-03-04T10:00:00Z", "2025-03-04T11:00:00Z")[1]["error"]["code"], "quota_exceeded")
# patch
s, pb, _ = req("PATCH", "/bookings/4", {"title": "hi"}, tok=t1, h=NOW); check("patch", (s, pb["title"], pb["version"]), (200, "hi", 2))
check("patch extra", req("PATCH", "/bookings/4", {"status": "x"}, tok=t1, h=NOW)[1]["error"]["field"], "status")
check("patch wl", req("PATCH", "/bookings/3", {"start": "2025-03-03T08:00:00Z"}, tok=t3, h=NOW)[1]["error"]["code"], "invalid_state")
s, pb, _ = req("PATCH", "/bookings/2", {"start": "2025-03-03T08:00:00Z", "end": "2025-03-03T09:00:00Z"}, tok=t2, h=NOW)
check("resched", (s, pb["version"]), (200, 3))
check("promo3b", req("GET", "/bookings/3", tok=t3)[1]["status"], "confirmed")
# idempotency
k = {"Idempotency-Key": "abc", **NOW}
s1, i1, h1 = req("POST", "/bookings", raw='{"room_id":1,"start":"2025-03-10T06:00:00Z","end":"2025-03-10T07:00:00Z"}', tok=t2, h=k)
s2, i2, h2 = req("POST", "/bookings", raw='{ "end":"2025-03-10T07:00:00Z", "room_id":1,"start":"2025-03-10T06:00:00Z"}', tok=t2, h=k)
check("idem", (s1, i1, h1.get("Location")), (s2, i2, h2.get("Location")))
check("idem mm", req("POST", "/bookings", {"room_id": 1}, tok=t2, h=k)[1]["error"]["code"], "idempotency_mismatch")
s, l, _ = req("POST", "/bookings", raw='nope', tok=t2, h={"Idempotency-Key": "bad"}); check("idem bad", s, 400)
check("idem bad2", req("POST", "/bookings", raw='nope', tok=t2, h={"Idempotency-Key": "bad"})[0], 400)
check("big", req("POST", "/bookings", raw="x" * 70000, tok="zz")[0], 413)
# list paging
allb = []
cur = None
while True:
    q = "/bookings?limit=2" + ("&cursor=" + cur if cur else "")
    s, l, _ = req("GET", q, tok=A); allb += [b["id"] for b in l["items"]]; cur = l["next_cursor"]
    if not cur: break
check("paging", sorted(allb), list(range(1, 8)))
check("list bad", req("GET", "/bookings?limit=0", tok=A)[1]["error"]["field"], "limit")
check("list user", [b["id"] for b in req("GET", "/bookings?status=confirmed", tok=t1)[1]["items"]], [4, 5, 6])
# concurrency
sn, results = [], []
for i in range(20):
    sn.append(req("POST", "/users", {"name": "c%d" % i})[1]["token"])
def go(t): results.append(bk(t, "2025-03-17T06:00:00Z", "2025-03-17T07:00:00Z")[0])
ths = [threading.Thread(target=go, args=(t,)) for t in sn]
[t.start() for t in ths]; [t.join() for t in ths]
check("conc", sorted(results).count(201), 1)
p.send_signal(signal.SIGKILL); p.wait()
p = start()
check("restart", req("GET", "/bookings/2", tok=t2)[1]["version"], 3)
check("restart idem", req("POST", "/bookings", raw='{"room_id":1,"start":"2025-03-10T06:00:00Z","end":"2025-03-10T07:00:00Z"}', tok=t2, h=k)[1], i1)
s, b, _ = bk(t2, "2025-03-24T06:00:00Z", "2025-03-24T07:00:00Z"); check("id after restart", b["id"], 9)
p.send_signal(signal.SIGTERM); p.wait()
print("fails:", fails)
