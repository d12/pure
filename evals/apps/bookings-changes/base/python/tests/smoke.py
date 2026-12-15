import json, os, subprocess, sys, tempfile, time, http.client, threading, signal
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = 18765
D = tempfile.mkdtemp()
def start():
    p = subprocess.Popen([ROOT + "/run"], cwd="/", env=dict(os.environ, PORT=str(PORT), DATA_DIR=D, ADMIN_TOKEN="admintok"))
    for _ in range(100):
        try:
            http.client.HTTPConnection("127.0.0.1", PORT).request("GET", "/me"); break
        except OSError: time.sleep(0.05)
    return p
def req(m, path, body=None, tok=None, h=None, raw=None):
    c = http.client.HTTPConnection("127.0.0.1", PORT)
    hd = dict(h or {})
    if tok: hd["Authorization"] = "Bearer " + tok
    data = raw if raw is not None else (json.dumps(body) if body is not None else None)
    c.request(m, path, body=data, headers=hd)
    r = c.getresponse(); b = r.read()
    return r.status, json.loads(b) if b else None, dict(r.getheaders())
fails = 0
def eq(a, b, msg=""):
    global fails
    if a != b: fails += 1; print("FAIL", msg, a, "!=", b)
p = start()
A = "admintok"
s, u1, _ = req("POST", "/users", {"name": "  alice \n"}); eq((s, u1["name"], u1["id"]), (201, "alice", 1))
s, u2, _ = req("POST", "/users", {"name": "bob"}); s, u3, _ = req("POST", "/users", {"name": "carol"})
eq(req("GET", "/me", tok=A)[1], {"id": 0, "name": "admin"})
eq(req("GET", "/me", tok=u1["token"])[1], {"id": 1, "name": "alice"})
eq(req("GET", "/me")[0], 401); eq(req("GET", "/me/")[0], 404); eq(req("DELETE", "/me")[0], 405)
eq(req("GET", "/rooms/01", tok=A)[0], 404)
eq(req("POST", "/rooms", {"name": "x"}, tok=u1["token"])[0], 403)
room = {"name": "Room A", "tz": "+02:00", "open": "08:00", "close": "18:00", "days": ["mon", "sun"]}
s, r, _ = req("POST", "/rooms", room, tok=A); eq((s, r["id"], r["days"]), (201, 1, ["mon", "sun"]))
eq(req("POST", "/rooms", dict(room, name="room a"), tok=A)[0], 409)
eq(req("POST", "/rooms", dict(room, zz=1, aa=2), tok=A)[1]["error"]["field"], "aa")
eq(req("POST", "/rooms", dict(room, open="18:00"), tok=A)[1]["error"]["field"], "close")
eq(req("POST", "/rooms", dict(room, tz="+14:15"), tok=A)[1]["error"]["field"], "tz")
eq(req("PATCH", "/rooms/1", {"open": "19:00"}, tok=A)[1]["error"]["field"], "close")
eq(req("PATCH", "/rooms/1", {"days": ["sun", "mon"]}, tok=A)[1]["days"], ["mon", "sun"])
eq(req("POST", "/rooms", raw="[1]", tok=A)[1]["error"]["code"], "bad_json")
eq(req("POST", "/rooms", raw="x"*70000, tok=A)[0], 413)
NOW = {"X-Now": "2025-03-01T00:00:00Z"}
t1 = u1["token"]
b = {"room_id": 1, "start": "2025-03-03T06:00:00Z", "end": "2025-03-03T07:00:00Z"}
s, bk, hd = req("POST", "/bookings", b, tok=t1, h=NOW); eq((s, bk["status"], hd.get("ETag"), hd.get("Location")), (201, "confirmed", '"1"', "/bookings/1"))
eq(req("POST", "/bookings", dict(b, start="2025-03-03T05:45:00Z", end="2025-03-03T06:15:00Z"), tok=t1, h=NOW)[1]["error"]["code"], "slot_invalid")
eq(req("POST", "/bookings", b, tok=u2["token"], h=NOW)[1]["error"]["code"], "conflict")
s, w2, _ = req("POST", "/bookings", dict(b, waitlist=True), tok=u2["token"], h=NOW); eq(w2["status"], "waitlisted")
s, w3, _ = req("POST", "/bookings", dict(b, start="2025-03-03T06:30:00Z", end="2025-03-03T07:30:00Z", waitlist=True), tok=u3["token"], h=NOW); eq(w3["status"], "waitlisted")
eq(req("GET", "/rooms/1/availability?date=2025-03-03", tok=t1)[1]["free"], [{"start": "2025-03-03T07:00:00Z", "end": "2025-03-03T16:00:00Z"}])
eq(req("GET", "/rooms/1/availability?date=2025-03-04", tok=t1)[1]["free"], [])
eq(req("GET", "/bookings/1", tok=u2["token"])[0], 404)
eq(req("POST", "/bookings/1/cancel", tok=t1, h=dict(NOW, **{"If-Match": "2"}))[0], 412)
s, c, _ = req("POST", "/bookings/1/cancel", tok=t1, h=dict(NOW, **{"If-Match": '"1"'})); eq((s, c["status"], c["version"]), (200, "cancelled", 2))
eq(req("GET", "/bookings/2", tok=A)[1]["status"], "confirmed"); eq(req("GET", "/bookings/2", tok=A)[1]["version"], 2)
eq(req("GET", "/bookings/3", tok=A)[1]["status"], "waitlisted")
# quota
for i in range(3):
    st = "2025-03-09T%02d:00:00Z" % (6 + i); en = "2025-03-09T%02d:00:00Z" % (7 + i)
    eq(req("POST", "/bookings", {"room_id": 1, "start": st, "end": en}, tok=t1, h=NOW)[0], 201)
eq(req("POST", "/bookings", {"room_id": 1, "start": "2025-03-09T10:00:00Z", "end": "2025-03-09T11:00:00Z"}, tok=t1, h=NOW)[1]["error"]["code"], "quota_exceeded")
# patch
s, pb, _ = req("PATCH", "/bookings/6", {"title": "hi", "end": "2025-03-09T09:30:00Z"}, tok=t1, h=NOW); eq((s, pb["title"], pb["end"], pb["version"]), (200, "hi", "2025-03-09T09:30:00Z", 2))
eq(req("PATCH", "/bookings/4", {"status": "x"}, tok=t1, h=NOW)[1]["error"]["field"], "status")
eq(req("PATCH", "/bookings/4", {"end": "2025-03-09T08:30:00Z"}, tok=t1, h=NOW)[1]["error"]["code"], "conflict")
# list paging
s, l, _ = req("GET", "/bookings?limit=2", tok=A); eq(len(l["items"]), 2)
seen = [x["id"] for x in l["items"]]
while l["next_cursor"]:
    s, l, _ = req("GET", "/bookings?limit=2&cursor=" + l["next_cursor"], tok=A); seen += [x["id"] for x in l["items"]]
eq(sorted(seen), [1, 2, 3, 4, 5, 6]); eq(len(seen), 6)
eq(req("GET", "/bookings?limit=0", tok=A)[1]["error"]["field"], "limit")
eq(len(req("GET", "/bookings?status=waitlisted", tok=A)[1]["items"]), 1)
# idempotency
k = {"Idempotency-Key": "abc"}; k.update(NOW)
bb = {"room_id": 1, "start": "2025-03-16T06:00:00Z", "end": "2025-03-16T07:00:00Z"}
r1 = req("POST", "/bookings", bb, tok=u2["token"], h=k)
r2 = req("POST", "/bookings", raw='{ "end":"2025-03-16T07:00:00Z","room_id":1, "start":"2025-03-16T06:00:00Z"}', tok=u2["token"], h=k)
eq(r1[:2], r2[:2]); eq(r2[2].get("Location"), "/bookings/7")
eq(req("POST", "/bookings", dict(bb, title="x"), tok=u2["token"], h=k)[1]["error"]["code"], "idempotency_mismatch")
# concurrency
users = [req("POST", "/users", {"name": "u%d" % i})[1]["token"] for i in range(20)]
res = []
def go(t): res.append(req("POST", "/bookings", {"room_id": 1, "start": "2025-03-23T06:00:00Z", "end": "2025-03-23T07:00:00Z"}, tok=t, h=NOW)[0])
ths = [threading.Thread(target=go, args=(t,)) for t in users]; [t.start() for t in ths]; [t.join() for t in ths]
eq(sorted(res).count(201), 1)
# restart
p.send_signal(signal.SIGTERM); p.wait()
p = start()
eq(req("GET", "/me", tok=t1)[1]["id"], 1)
eq(req("POST", "/bookings", raw='{"room_id":1,"start":"2025-03-16T06:00:00Z","end":"2025-03-16T07:00:00Z"}', tok=u2["token"], h=k)[1], r1[1])
s, x, _ = req("POST", "/users", {"name": "after"}); eq(x["id"], 24)
p.kill(); p.wait()
p = start(); eq(req("GET", "/me", tok=x["token"])[1]["name"], "after")
p.terminate(); p.wait()
print("fails:", fails)
