#!/usr/bin/env python3
"""Soak test for Pure Draw (apps/excalidraw, docs/deploy.md): its real server (`pure serve` with the database, live rooms
and the built front end) under a steady load for a long run, with each worker's memory sampled every 15 s, as
tests/soak.py does for the feed app.  The load is what people drawing together send:

  - rooms of 4 editors: each editor holds a WebSocket, subscribes to its room, puts 1 to 3 changed elements every
    50-200 ms (a drag), and reads what the others put (pushed by --push);
  - every editor leaves and rejoins its room now and then (a new socket, subscribe from 0: the whole room again);
  - page loads (the server renders the app's first step) and files (the Wasm module, the shim) on fresh connections.

Rooms grow while they are drawn in (every put is kept in the room's log), so the database grows; memory must not.

    python3 tests/soak-draw.py [MINUTES] [ROOMS]     # default 10 minutes, 4 rooms (16 editors)
Exit 1 when the malloc heap grows more than 4 MB per worker over the second half of the run, descriptors grow, or a
request fails.
"""
import os, sys, time, socket, subprocess, threading, random, json, collections, shutil, re, struct, base64

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MIN = float(sys.argv[1]) if len(sys.argv) > 1 else 10
ROOMS = int(sys.argv[2]) if len(sys.argv) > 2 else 4
W, PORT, HP = os.environ.get("SOAK_DIR", "/tmp/pure-soak-draw"), int(os.environ.get("SOAK_PORT", "9411")), int(os.environ.get("SOAK_PORT", "9411")) + 1
shutil.rmtree(W, ignore_errors=True); os.makedirs(W)
subprocess.run(["sh", "apps/excalidraw/build.sh", W + "/ui"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
files = subprocess.check_output(["sh", "apps/excalidraw/build.sh", "--files"], cwd=ROOT).decode().split()
cmd = [ROOT + "/build/pure", "serve"] + files + ["xv.main", "--frame", "live.framer", "--trap", "live.trap", "--push", "xv.push",
       "--files", "ui=" + W + "/ui", "--port", str(PORT), "--health-port", str(HP), "--db", W + "/db", "--workers", "2", "--metrics", W + "/metrics.prom"] + os.environ.get("SOAK_ARGS", "").split()
srv = subprocess.Popen(cmd, cwd=ROOT, stdout=open(W + "/server.log", "w"), stderr=subprocess.STDOUT, start_new_session=True)

def http_get(path):
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    try:
        s.sendall(("GET %s HTTP/1.1\r\nhost: 127.0.0.1:%d\r\naccept-encoding: gzip, br\r\n\r\n" % (path, PORT)).encode()); buf = b""
        while b"\r\n\r\n" not in buf:
            k = s.recv(65536)
            if not k: raise ConnectionError("eof")
            buf += k
        head, rest = buf.split(b"\r\n\r\n", 1); m = re.search(rb"content-length: *(\d+)", head, re.I); n = int(m.group(1)) if m else 0
        while len(rest) < n:
            k = s.recv(65536)
            if not k: raise ConnectionError("eof")
            rest += k
        return int(head.split(b" ")[1])
    finally: s.close()

class Ws:  # a minimal WebSocket client: masked text frames out, every frame in counted and dropped
    def __init__(self):
        self.s = socket.create_connection(("127.0.0.1", PORT), timeout=10); key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET /live HTTP/1.1\r\nhost: 127.0.0.1:%d\r\norigin: http://127.0.0.1:%d\r\nupgrade: websocket\r\nconnection: Upgrade\r\n"
                        "sec-websocket-key: %s\r\nsec-websocket-version: 13\r\n\r\n" % (PORT, PORT, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            k = self.s.recv(65536)
            if not k: raise ConnectionError("eof in handshake")
            buf += k
        if b" 101 " not in buf.split(b"\r\n", 1)[0]: raise ConnectionError("no upgrade: %r" % buf[:80])
        self.buf = buf.split(b"\r\n\r\n", 1)[1]; self.frames = 0; self.s.setblocking(False)
    def send(self, obj):
        p = json.dumps(obj).encode(); m = os.urandom(4); n = len(p)
        h = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536 else bytes([0x80 | 127]) + struct.pack(">Q", n))
        data = h + m + bytes(b ^ m[i % 4] for i, b in enumerate(p)); self.s.setblocking(True); self.s.sendall(data); self.s.setblocking(False)
    def drain(self):  # read whatever the server pushed; raises on a closed socket
        while True:
            try: k = self.s.recv(1 << 20)
            except BlockingIOError: break
            if not k: raise ConnectionError("eof")
            self.buf += k
        while len(self.buf) >= 2:
            n = self.buf[1] & 127; o = 2
            if n == 126: n, o = struct.unpack(">H", self.buf[2:4])[0], 4
            elif n == 127: n, o = struct.unpack(">Q", self.buf[2:10])[0], 10
            if len(self.buf) < o + n: break
            if self.buf[0] & 15 == 8: raise ConnectionError("closed by the server")
            self.buf = self.buf[o + n:]; self.frames += 1
    def close(self): self.s.close()

for _ in range(300):
    try: http_get("/"); break
    except Exception:
        if srv.poll() is not None: raise SystemExit("FAIL: the server did not start: " + open(W + "/server.log").read())
        time.sleep(0.1)

stop = threading.Event(); count = collections.Counter(); lock = threading.Lock(); ver = [1]
def element(r, eid):
    with lock: ver[0] += 1; v = ver[0]
    f = [eid, str(r.choice((1, 2, 3))), str(r.randrange(2000)), str(r.randrange(2000)), str(r.randrange(10, 400)), str(r.randrange(10, 300)),
         "#1e1e1e", "transparent", "1", "2", "1", "100", "20", str(r.randrange(1 << 30)), str(v), str(r.randrange(1 << 40)), "0", str(v), "", ""]
    return "\t".join(f)
def editor(k):
    r = random.Random(k); room = "room%d" % (k % ROOMS); ws = None; mine = ["e%d_%d" % (k, i) for i in range(40)]; puts = 0
    while not stop.is_set():
        try:
            if ws is None:
                ws = Ws(); ws.send({"command": "subscribe", "channel": "room", "room": room, "after": 0})
                with lock: count["ws open"] += 1
            els = "".join(element(r, r.choice(mine)) + "\n" for _ in range(r.randint(1, 3)))
            ws.send({"command": "put", "channel": "room", "room": room, "els": els}); puts += 1
            with lock: count["put"] += 1
            time.sleep(r.uniform(0.05, 0.2)); ws.drain()
            if r.random() < 0.01: ws.close(); ws = None  # leaves and comes back: subscribes from 0, the whole room again
        except Exception as e:
            with lock: count[type(e).__name__ + ": " + str(e)[:60]] += 1
            if ws: ws.close()
            ws = None; time.sleep(0.05)
def visitor(k):
    r = random.Random(1000 + k)
    while not stop.is_set():
        p = r.choice(["/", "/r/room%d" % r.randrange(ROOMS), "/ui.js", "/draw.wasm", "/xd.css", "/nope"])
        try:
            st = http_get(p)
            with lock: count[st] += 1
        except Exception as e:
            with lock: count[type(e).__name__] += 1
        time.sleep(0.05)

def pids():
    out = subprocess.run(["pgrep", "-P", str(srv.pid)], capture_output=True, text=True).stdout.split()
    return [srv.pid] + [int(p) for p in out]
def sample():
    anon = rss = fds = 0
    for p in pids():
        try:
            st = open("/proc/%d/status" % p).read()
            anon += int(re.search(r"RssAnon:\s+(\d+)", st).group(1)); rss += int(re.search(r"VmRSS:\s+(\d+)", st).group(1))
            fds += len(os.listdir("/proc/%d/fd" % p))
        except (FileNotFoundError, AttributeError): pass
    m = open(W + "/metrics.prom").read() if os.path.exists(W + "/metrics.prom") else ""
    def met(n): x = re.search(r"^pure_%s (\d+)" % n, m, re.M); return int(x.group(1)) if x else 0
    return anon / 1024, (met("heap_bytes") - met("cache_bytes")) / 1048576, rss / 1024, fds, os.path.getsize(W + "/db/data") / 1048576, met("db_commit")

ts = [threading.Thread(target=editor, args=(k,)) for k in range(4 * ROOMS)] + [threading.Thread(target=visitor, args=(k,)) for k in range(2)]
[t.start() for t in ts]
t0 = time.time(); samples = []; warm = min(120, MIN * 60 / 5)
print("minute  anon-MB  heap-MB  rss-MB  fds  db-MB  commits  puts  pages+files", flush=True)  # heap: malloc'd less the function cache
while time.time() - t0 < MIN * 60:
    time.sleep(15); a, hp, r, f, d, c = sample(); t = (time.time() - t0) / 60; samples.append((t, a, hp, r, f, d, c))
    with lock: n = sum(v for k, v in count.items() if isinstance(k, int)); np_ = count["put"]
    print("%6.1f  %7.1f  %7.1f  %6.1f  %3d  %5.1f  %7d  %6d  %8d" % (t, a, hp, r, f, d, c, np_, n), flush=True)
stop.set(); [t.join() for t in ts]
print("answers", dict(count))
srv.terminate(); srv.wait(timeout=30)
after = [s for s in samples if s[0] * 60 >= warm]
if len(after) < 4: print("soak-draw: too short to judge"); sys.exit(0)
late = after[len(after) // 2:]; nw = 2
(t1, a1, h1, _, f1, d1, c1), (t2, a2, h2, _, f2, d2, c2) = late[0], late[-1]
print("after warm-up: anonymous memory %+.1f MB per worker (second half %+.2f MB per 10 min), malloc heap %+.2f MB per worker in the second half, descriptors %+d, database %.0f bytes per commit"
      % ((after[-1][1] - after[0][1]) / nw, (a2 - a1) / max(t2 - t1, 1e-9) * 10 / nw, (h2 - h1) / nw, f2 - f1, (d2 - d1) * 1048576 / max(c2 - c1, 1)))
bad = (h2 - h1) / nw > 4 or f2 - f1 > 4 or any(isinstance(k, str) and k not in ("put", "ws open") for k in count) or any(isinstance(k, int) and k >= 500 for k in count)
print("soak-draw:", "FAIL" if bad else "PASS"); sys.exit(1 if bad else 0)
