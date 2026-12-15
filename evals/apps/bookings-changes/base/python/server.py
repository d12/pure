"""bookings: a room booking service (stdlib only)."""
import json
import os
import re
import secrets
import signal
import sys
import threading
import time
import calendar
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl

MAX_BODY = 65536
DAYS = ["mon", "tue", "wed", "thu", "fri", "sat", "sun"]
TS_RE = re.compile(r"^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})Z$")
DATE_RE = re.compile(r"^(\d{4})-(\d{2})-(\d{2})$")
HM_RE = re.compile(r"^(\d{2}):(\d{2})$")
TZ_RE = re.compile(r"^([+-])(\d{2}):(\d{2})$")
ID_SEG = r"([1-9][0-9]*)"
WS = " \t\n\r"


class ApiError(Exception):
    def __init__(self, status, code, message, field=None):
        self.status, self.code, self.message, self.field = status, code, message, field


def verr(field, msg="invalid value"):
    return ApiError(422, "validation", msg, field)


# ---------- time helpers ----------

def parse_ts(s):
    if not isinstance(s, str):
        return None
    m = TS_RE.match(s)
    if not m:
        return None
    y, mo, d, h, mi, se = map(int, m.groups())
    if y < 1 or not (1 <= mo <= 12) or h > 23 or mi > 59 or se > 59:
        return None
    if not (1 <= d <= calendar.monthrange(y, mo)[1]):
        return None
    return calendar.timegm((y, mo, d, h, mi, se, 0, 0, 0))


def parse_date(s):
    if not isinstance(s, str):
        return None
    m = DATE_RE.match(s)
    if not m:
        return None
    y, mo, d = map(int, m.groups())
    if y < 1 or not (1 <= mo <= 12) or not (1 <= d <= calendar.monthrange(y, mo)[1]):
        return None
    return calendar.timegm((y, mo, d, 0, 0, 0, 0, 0, 0)) // 86400


def fmt_ts(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t))


def hm_minutes(s):
    """Minutes of HH:MM (00:00..24:00), or None."""
    if not isinstance(s, str):
        return None
    m = HM_RE.match(s)
    if not m:
        return None
    h, mi = int(m.group(1)), int(m.group(2))
    if h == 24 and mi == 0:
        return 1440
    if h > 23 or mi > 59:
        return None
    return h * 60 + mi


def tz_minutes(s):
    if not isinstance(s, str):
        return None
    m = TZ_RE.match(s)
    if not m:
        return None
    h, mi = int(m.group(2)), int(m.group(3))
    if mi not in (0, 15, 30, 45):
        return None
    v = h * 60 + mi
    if m.group(1) == "-":
        v = -v
    if v < -720 or v > 840:
        return None
    return v


def trim_name(v):
    if not isinstance(v, str):
        return None
    v = v.strip(WS)
    if not (1 <= len(v) <= 50):
        return None
    return v


def ascii_lower(s):
    return "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in s)


def bytewise_first_unknown(body, known):
    unk = [k for k in body if k not in known]
    if unk:
        unk.sort(key=lambda k: k.encode("utf-8", "surrogatepass"))
        return unk[0]
    return None


def is_int(v):
    return isinstance(v, int) and not isinstance(v, bool)


# ---------- state ----------

class Store:
    def __init__(self, data_dir):
        self.users = {}       # id -> {id,name,token}
        self.tokens = {}      # token -> id
        self.rooms = {}       # id -> room dict (api form)
        self.bookings = {}    # id -> {id,room_id,user_id,title,start(int),end(int),status,version}
        self.idem = {}        # (user_id,key) -> {body_key,status,body,headers}
        self.next = {"user": 1, "room": 1, "booking": 1}
        self.path = os.path.join(data_dir, "journal.jsonl")
        self._load()
        self.f = open(self.path, "ab")

    def _apply(self, op):
        t = op["t"]
        if t == "user":
            u = op["v"]
            self.users[u["id"]] = u
            self.tokens[u["token"]] = u["id"]
            self.next["user"] = max(self.next["user"], u["id"] + 1)
        elif t == "room":
            r = op["v"]
            self.rooms[r["id"]] = r
            self.next["room"] = max(self.next["room"], r["id"] + 1)
        elif t == "booking":
            b = op["v"]
            self.bookings[b["id"]] = b
            self.next["booking"] = max(self.next["booking"], b["id"] + 1)
        elif t == "idem":
            v = op["v"]
            self.idem[(v["user"], v["key"])] = v

    def _load(self):
        if not os.path.exists(self.path):
            return
        with open(self.path, "rb") as f:
            data = f.read()
        good = 0
        for line in data.split(b"\n"):
            if not line:
                good += 1
                continue
            try:
                rec = json.loads(line)
            except Exception:
                break  # torn tail write
            for op in rec:
                self._apply(op)
            good += len(line) + 1
        if good < len(data):
            with open(self.path, "r+b") as f:
                f.truncate(min(good, len(data)))

    def commit(self, ops):
        if not ops:
            return
        for op in ops:
            self._apply(op)
        line = json.dumps(ops, separators=(",", ":"), ensure_ascii=True).encode() + b"\n"
        self.f.write(line)
        self.f.flush()
        os.fsync(self.f.fileno())


# ---------- app logic ----------

def booking_out(b):
    return {"id": b["id"], "room_id": b["room_id"], "user_id": b["user_id"], "title": b["title"],
            "start": fmt_ts(b["start"]), "end": fmt_ts(b["end"]), "status": b["status"],
            "version": b["version"]}


def fits_hours(room, start, end):
    off = tz_minutes(room["tz"]) * 60
    ls = start + off
    day = ls // 86400
    if DAYS[(day + 3) % 7] not in room["days"]:
        return False
    base = day * 86400
    return ls >= base + hm_minutes(room["open"]) * 60 and end + off <= base + hm_minutes(room["close"]) * 60


class App:
    def __init__(self, store, admin_token):
        self.s = store
        self.admin = admin_token
        self.lock = threading.Lock()

    # each handler returns (status, body_dict, headers) and may append to self.ops
    def handle(self, method, path, query, headers, body):
        with self.lock:
            self.ops = []
            try:
                res = self._dispatch(method, path, query, headers, body)
            except ApiError as e:
                res = self._err(e)
            self.s.commit(self.ops)
            return res

    @staticmethod
    def _err(e):
        err = {"code": e.code, "message": e.message}
        if e.field is not None:
            err["field"] = e.field
        return e.status, {"error": err}, {}

    def _route(self, method, path):
        routes = [
            (r"/users", {"POST": "create_user"}),
            (r"/me", {"GET": "me"}),
            (r"/rooms", {"GET": "list_rooms", "POST": "create_room"}),
            (r"/rooms/" + ID_SEG, {"GET": "get_room", "PATCH": "patch_room"}),
            (r"/rooms/" + ID_SEG + r"/availability", {"GET": "availability"}),
            (r"/bookings", {"GET": "list_bookings", "POST": "create_booking"}),
            (r"/bookings/" + ID_SEG, {"GET": "get_booking", "PATCH": "patch_booking"}),
            (r"/bookings/" + ID_SEG + r"/cancel", {"POST": "cancel_booking"}),
        ]
        for pat, methods in routes:
            m = re.fullmatch(pat, path)
            if m:
                if method not in methods:
                    raise ApiError(405, "method_not_allowed", "method not allowed")
                return methods[method], [int(g) for g in m.groups()]
        raise ApiError(404, "not_found", "unknown path")

    def _dispatch(self, method, path, query, headers, body):
        name, args = self._route(method, path)
        if body is None:
            raise ApiError(413, "too_large", "request body too large")
        if name == "create_user":
            return self.create_user(body)
        auth = headers.get("Authorization")
        if auth is None or not auth.startswith("Bearer "):
            raise ApiError(401, "unauthorized", "missing or invalid authorization")
        tok = auth[7:]
        if self.admin and tok == self.admin:
            user = 0
        elif tok in self.s.tokens:
            user = self.s.tokens[tok]
        else:
            raise ApiError(401, "unauthorized", "unknown token")
        self.now = parse_ts(headers.get("X-Now"))
        if self.now is None:
            self.now = int(time.time())
        if name in ("create_room", "patch_room") and user != 0:
            raise ApiError(403, "forbidden", "admin only")
        if name == "create_booking" and user == 0:
            raise ApiError(403, "forbidden", "users only")
        return getattr(self, name)(user, args, query, headers, body)

    @staticmethod
    def _json(body):
        try:
            v = json.loads(body.decode("utf-8"), parse_constant=lambda c: (_ for _ in ()).throw(ValueError(c)))
        except Exception:
            raise ApiError(400, "bad_json", "body is not valid JSON")
        if not isinstance(v, dict):
            raise ApiError(400, "bad_json", "body is not a JSON object")
        return v

    # --- users ---
    def create_user(self, body):
        d = self._json(body)
        name = trim_name(d.get("name"))
        if name is None:
            raise verr("name", "name must be 1 to 50 characters")
        uid = self.s.next["user"]
        tok = secrets.token_urlsafe(24)
        while tok in self.s.tokens:
            tok = secrets.token_urlsafe(24)
        self.ops.append({"t": "user", "v": {"id": uid, "name": name, "token": tok}})
        self.s._apply(self.ops[-1])
        return 201, {"id": uid, "name": name, "token": tok}, {}

    def me(self, user, args, query, headers, body):
        if user == 0:
            return 200, {"id": 0, "name": "admin"}, {}
        u = self.s.users[user]
        return 200, {"id": u["id"], "name": u["name"]}, {}

    # --- rooms ---
    def _room_or_404(self, rid):
        r = self.s.rooms.get(rid)
        if r is None:
            raise ApiError(404, "not_found", "room not found")
        return r

    def _validate_room(self, d, base):
        known = ("name", "tz", "open", "close", "days")
        merged = dict(base) if base else {}
        if "name" in d or base is None:
            n = trim_name(d.get("name"))
            if n is None:
                raise verr("name")
            merged["name"] = n
        if "tz" in d or base is None:
            if tz_minutes(d.get("tz")) is None:
                raise verr("tz")
            merged["tz"] = d["tz"]
        if "open" in d or base is None:
            o = hm_minutes(d.get("open"))
            if o is None or o % 15 or o > 1425:
                raise verr("open")
            merged["open"] = d["open"]
        if "close" in d or base is None:
            c = hm_minutes(d.get("close"))
            if c is None or c % 15 or c < 15:
                raise verr("close")
            merged["close"] = d["close"]
        if hm_minutes(merged["open"]) >= hm_minutes(merged["close"]):
            raise verr("close", "open must be before close")
        if "days" in d or base is None:
            days = d.get("days")
            if not isinstance(days, list) or not days or any(not isinstance(x, str) or x not in DAYS for x in days) \
                    or len(set(days)) != len(days):
                raise verr("days")
            merged["days"] = [x for x in DAYS if x in days]
        unk = bytewise_first_unknown(d, known)
        if unk is not None:
            raise verr(unk, "unknown member")
        lname = ascii_lower(merged["name"])
        for r in self.s.rooms.values():
            if (base is None or r["id"] != base["id"]) and ascii_lower(r["name"]) == lname:
                raise ApiError(409, "conflict", "room name taken")
        return merged

    def create_room(self, user, args, query, headers, body):
        d = self._json(body)
        r = self._validate_room(d, None)
        r = {"id": self.s.next["room"], "name": r["name"], "tz": r["tz"], "open": r["open"],
             "close": r["close"], "days": r["days"]}
        self.ops.append({"t": "room", "v": r})
        self.s._apply(self.ops[-1])
        return 201, dict(r), {}

    def patch_room(self, user, args, query, headers, body):
        base = self._room_or_404(args[0])
        d = self._json(body)
        r = self._validate_room(d, base)
        self.ops.append({"t": "room", "v": r})
        self.s._apply(self.ops[-1])
        return 200, dict(r), {}

    def list_rooms(self, user, args, query, headers, body):
        return 200, {"items": [self.s.rooms[k] for k in sorted(self.s.rooms)]}, {}

    def get_room(self, user, args, query, headers, body):
        return 200, self._room_or_404(args[0]), {}

    def availability(self, user, args, query, headers, body):
        room = self._room_or_404(args[0])
        ds = query.get("date")
        day = parse_date(ds)
        if day is None:
            raise verr("date")
        free = []
        if DAYS[(day + 3) % 7] in room["days"]:
            off = tz_minutes(room["tz"]) * 60
            ws = day * 86400 + hm_minutes(room["open"]) * 60 - off
            we = day * 86400 + hm_minutes(room["close"]) * 60 - off
            busy = sorted((b["start"], b["end"]) for b in self.s.bookings.values()
                          if b["room_id"] == room["id"] and b["status"] == "confirmed"
                          and b["start"] < we and b["end"] > ws)
            cur = ws
            for s, e in busy:
                if s > cur:
                    free.append({"start": fmt_ts(cur), "end": fmt_ts(s)})
                cur = max(cur, e)
            if cur < we:
                free.append({"start": fmt_ts(cur), "end": fmt_ts(we)})
        return 200, {"date": ds, "free": free}, {}

    # --- bookings ---
    def _booking_or_404(self, user, bid):
        b = self.s.bookings.get(bid)
        if b is None or (user != 0 and b["user_id"] != user):
            raise ApiError(404, "not_found", "booking not found")
        return b

    def _check_if_match(self, headers, b):
        im = headers.get("If-Match")
        if im is None:
            return
        im = im.strip()
        v = str(b["version"])
        if im != v and im != '"' + v + '"':
            raise ApiError(412, "precondition_failed", "version mismatch")

    def _overlaps(self, room_id, s, e, exclude=None):
        for b in self.s.bookings.values():
            if b["room_id"] == room_id and b["status"] == "confirmed" and b["id"] != exclude \
                    and b["start"] < e and s < b["end"]:
                return True
        return False

    def _active_count(self, uid):
        return sum(1 for b in self.s.bookings.values()
                   if b["user_id"] == uid and b["status"] == "confirmed" and b["end"] > self.now)

    def _slot_ok(self, room, s, e):
        if s % 900 or e % 900 or e <= s or e - s > 4 * 3600 or s < self.now or not fits_hours(room, s, e):
            raise ApiError(422, "slot_invalid", "slot is not valid")

    def _save_booking(self, b):
        self.ops.append({"t": "booking", "v": dict(b)})
        self.s._apply(self.ops[-1])

    def _promote(self, room_id):
        bs = self.s.bookings.values()
        conf = [(b["start"], b["end"]) for b in bs if b["room_id"] == room_id and b["status"] == "confirmed"]
        counts = {}
        for b in bs:
            if b["status"] == "confirmed" and b["end"] > self.now:
                counts[b["user_id"]] = counts.get(b["user_id"], 0) + 1
        wl = sorted(b["id"] for b in bs if b["room_id"] == room_id and b["status"] == "waitlisted")
        for bid in wl:
            b = self.s.bookings[bid]
            s, e = b["start"], b["end"]
            if s >= self.now and counts.get(b["user_id"], 0) < 3 \
                    and not any(cs < e and s < ce for cs, ce in conf):
                self._save_booking(dict(b, status="confirmed", version=b["version"] + 1))
                conf.append((s, e))
                if e > self.now:
                    counts[b["user_id"]] = counts.get(b["user_id"], 0) + 1

    def _one(self, status, b, extra=None):
        h = {"ETag": '"%d"' % b["version"]}
        if extra:
            h.update(extra)
        return status, booking_out(b), h

    def create_booking(self, user, args, query, headers, body):
        key = headers.get("Idempotency-Key")
        if key is not None:
            try:
                bk = "j" + json.dumps(json.loads(body.decode("utf-8")), sort_keys=True, separators=(",", ":"))
            except Exception:
                bk = "b" + body.hex()
            rec = self.s.idem.get((user, key))
            if rec is not None:
                if rec["body_key"] != bk:
                    raise ApiError(422, "idempotency_mismatch", "idempotency key reused with a different body")
                return rec["status"], rec["body"], rec["headers"]
            try:
                res = self._create_booking(user, body)
            except ApiError as e:
                res = self._err(e)
            self.ops.append({"t": "idem", "v": {"user": user, "key": key, "body_key": bk, "status": res[0],
                                                "body": res[1], "headers": res[2]}})
            return res
        return self._create_booking(user, body)

    def _create_booking(self, user, body):
        d = self._json(body)
        rid = d.get("room_id")
        if not is_int(rid) or rid not in self.s.rooms:
            raise verr("room_id")
        s = parse_ts(d.get("start"))
        if s is None:
            raise verr("start")
        e = parse_ts(d.get("end"))
        if e is None:
            raise verr("end")
        title = d.get("title", "")
        if not isinstance(title, str) or len(title) > 100:
            raise verr("title")
        wl = d.get("waitlist", False)
        if not isinstance(wl, bool):
            raise verr("waitlist")
        unk = bytewise_first_unknown(d, ("room_id", "start", "end", "title", "waitlist"))
        if unk is not None:
            raise verr(unk, "unknown member")
        room = self.s.rooms[rid]
        self._slot_ok(room, s, e)
        status = "confirmed"
        if self._overlaps(rid, s, e):
            if not wl:
                raise ApiError(409, "conflict", "slot overlaps a confirmed booking")
            status = "waitlisted"
        if status == "confirmed" and self._active_count(user) >= 3:
            raise ApiError(409, "quota_exceeded", "too many upcoming bookings")
        b = {"id": self.s.next["booking"], "room_id": rid, "user_id": user, "title": title,
             "start": s, "end": e, "status": status, "version": 1}
        self._save_booking(b)
        return self._one(201, b, {"Location": "/bookings/%d" % b["id"]})

    def get_booking(self, user, args, query, headers, body):
        return self._one(200, self._booking_or_404(user, args[0]))

    def patch_booking(self, user, args, query, headers, body):
        b = self._booking_or_404(user, args[0])
        self._check_if_match(headers, b)
        d = self._json(body)
        s = e = None
        if "start" in d:
            s = parse_ts(d["start"])
            if s is None:
                raise verr("start")
        if "end" in d:
            e = parse_ts(d["end"])
            if e is None:
                raise verr("end")
        if "title" in d:
            t = d["title"]
            if not isinstance(t, str) or len(t) > 100:
                raise verr("title")
        unk = bytewise_first_unknown(d, ("start", "end", "title"))
        if unk is not None:
            raise verr(unk, "unknown member")
        if b["status"] == "cancelled":
            raise ApiError(409, "invalid_state", "booking is cancelled")
        nb = dict(b, version=b["version"] + 1)
        slot_changed = False
        if "start" in d or "end" in d:
            if b["status"] != "confirmed" or b["start"] < self.now:
                raise ApiError(409, "invalid_state", "booking cannot be rescheduled")
            ns = s if s is not None else b["start"]
            ne = e if e is not None else b["end"]
            self._slot_ok(self.s.rooms[b["room_id"]], ns, ne)
            if self._overlaps(b["room_id"], ns, ne, exclude=b["id"]):
                raise ApiError(409, "conflict", "slot overlaps a confirmed booking")
            slot_changed = (ns, ne) != (b["start"], b["end"])
            nb["start"], nb["end"] = ns, ne
        if "title" in d:
            nb["title"] = d["title"]
        self._save_booking(nb)
        if slot_changed:
            self._promote(b["room_id"])
        return self._one(200, self.s.bookings[b["id"]])

    def cancel_booking(self, user, args, query, headers, body):
        b = self._booking_or_404(user, args[0])
        self._check_if_match(headers, b)
        if b["status"] == "cancelled":
            raise ApiError(409, "invalid_state", "already cancelled")
        if b["status"] == "confirmed" and b["end"] <= self.now:
            raise ApiError(409, "invalid_state", "booking already ended")
        was = b["status"]
        self._save_booking(dict(b, status="cancelled", version=b["version"] + 1))
        if was == "confirmed":
            self._promote(b["room_id"])
        return self._one(200, self.s.bookings[b["id"]])

    def list_bookings(self, user, args, query, headers, body):
        rid = query.get("room_id")
        if rid is not None:
            if not re.fullmatch(r"[0-9]+", rid):
                raise verr("room_id")
            rid = int(rid)
        st = query.get("status")
        if st is not None and st not in ("confirmed", "waitlisted", "cancelled"):
            raise verr("status")
        fr = query.get("from")
        if fr is not None:
            fr = parse_ts(fr)
            if fr is None:
                raise verr("from")
        to = query.get("to")
        if to is not None:
            to = parse_ts(to)
            if to is None:
                raise verr("to")
        lim = query.get("limit")
        if lim is not None:
            if not re.fullmatch(r"[0-9]{1,4}", lim) or not (1 <= int(lim) <= 100):
                raise verr("limit")
            lim = int(lim)
        else:
            lim = 20
        cur = query.get("cursor")
        if cur is not None:
            m = re.fullmatch(r"(-?[0-9]{1,15})\.([0-9]{1,15})", cur)
            if not m:
                raise verr("cursor")
            cur = (int(m.group(1)), int(m.group(2)))
        items = [b for b in self.s.bookings.values()
                 if (user == 0 or b["user_id"] == user)
                 and (rid is None or b["room_id"] == rid)
                 and (st is None or b["status"] == st)
                 and (fr is None or b["end"] > fr)
                 and (to is None or b["start"] < to)
                 and (cur is None or (b["start"], b["id"]) > cur)]
        items.sort(key=lambda b: (b["start"], b["id"]))
        page = items[:lim]
        nxt = None
        if len(items) > lim:
            nxt = "%d.%d" % (page[-1]["start"], page[-1]["id"])
        return 200, {"items": [booking_out(b) for b in page], "next_cursor": nxt}, {}


# ---------- HTTP ----------

APP = None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "bookings"
    sys_version = ""

    def log_message(self, *a):
        pass

    def _handle(self):
        try:
            n = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            n = 0
        if n < 0:
            n = 0
        body = b""
        if n > MAX_BODY:
            if n <= 16 * 1024 * 1024:
                self.rfile.read(n)
            else:
                self.close_connection = True
            body = None
        elif n:
            body = self.rfile.read(n)
        raw = self.path
        path, _, qs = raw.partition("?")
        query = {}
        for k, v in parse_qsl(qs, keep_blank_values=True):
            query.setdefault(k, v)
        status, obj, headers = APP.handle(self.command, path, query, self.headers, body)
        data = json.dumps(obj).encode("ascii")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        for k, v in headers.items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            try:
                self.wfile.write(data)
            except OSError:
                self.close_connection = True

    do_GET = do_POST = do_PATCH = do_PUT = do_DELETE = do_HEAD = do_OPTIONS = _handle


def main():
    global APP
    data_dir = os.environ.get("DATA_DIR", ".")
    APP = App(Store(data_dir), os.environ.get("ADMIN_TOKEN", ""))
    srv = ThreadingHTTPServer(("127.0.0.1", int(os.environ.get("PORT", "8080"))), Handler)
    srv.daemon_threads = True
    def term(*a):
        with APP.lock:
            os._exit(0)
    signal.signal(signal.SIGTERM, term)
    srv.serve_forever()


if __name__ == "__main__":
    main()
