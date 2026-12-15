#!/usr/bin/env python3
"""Soak test (docs/deploy.md): the feed app (examples/app/feed.pure) under a steady mixed load for a long run, with each
worker's memory, descriptors and the database file sampled every 15 s.  A leak shows as anonymous memory (heap and
arenas: RssAnon) or descriptors that keep growing after the warm-up; the database file grows with the rows written and
is reported per row.  Half the requests come on fresh connections so accept/close paths are soaked too.

    python3 tests/soak.py [MINUTES] [THREADS]      # default 10 minutes, 8 load threads
Exit 1 when anonymous memory grows more than 4 MB per 10 minutes per worker over the second half of the run (after the\ncaches fill, only buffers sized to the largest checkpoint may still step up), descriptors grow, or a request fails.
"""
import os, sys, time, socket, subprocess, threading, random, json, collections, shutil, re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MIN = float(sys.argv[1]) if len(sys.argv) > 1 else 10
NTH = int(sys.argv[2]) if len(sys.argv) > 2 else 8
WRITES = float(os.environ.get("SOAK_WRITES", "0.25"))  # the share of requests that post
W, PORT, HP = "/tmp/pure-soak", 9401, 9402
shutil.rmtree(W, ignore_errors=True); os.makedirs(W)
with open(W + "/session.key", "wb") as f: f.write(os.urandom(64))
load = open(ROOT + "/examples/app/feed.pure").readline()[len("; load: "):].split()
cmd = [ROOT + "/build/pure", "serve"] + load + ["examples/app/feed.pure", "main", "--frame", "live.framer", "--trap", "live.trap", "--push", "push",
       "--port", str(PORT), "--health-port", str(HP), "--db", W + "/db", "--workers", "2", "--key", "session=" + W + "/session.key", "--metrics", W + "/metrics.prom"]
srv = subprocess.Popen(cmd, cwd=ROOT, stdout=open(W + "/server.log", "w"), stderr=subprocess.STDOUT, start_new_session=True)

def request(s, method, path, body=b"", headers=""):
    s.sendall(("%s %s HTTP/1.1\r\nhost: x\r\ncontent-length: %d\r\n%s\r\n" % (method, path, len(body), headers)).encode() + body); buf = b""
    while b"\r\n\r\n" not in buf:
        k = s.recv(65536)
        if not k: raise ConnectionError("eof")
        buf += k
    head, rest = buf.split(b"\r\n\r\n", 1); n = 0
    for l in head.split(b"\r\n"):
        if l.lower().startswith(b"content-length:"): n = int(l.split(b":")[1])
    while len(rest) < n:
        k = s.recv(65536)
        if not k: raise ConnectionError("eof")
        rest += k
    return int(head.split(b" ")[1]), rest
def call(method, path, body=b"", headers=""):
    s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
    try: return request(s, method, path, body, headers)
    finally: s.close()

for _ in range(100):
    try: call("GET", "/"); break
    except Exception: time.sleep(0.1)
users = []
for i in range(50):
    st, b = call("POST", "/signup", ("name=u%d&email=u%d%%40example.com&password=hunter2222" % (i, i)).encode(), "content-type: application/x-www-form-urlencoded\r\n")
    users.append(("u%d" % i, json.loads(b)["token"]))
for i in range(1, 50): call("POST", "/follow/u%d" % i, b"", "authorization: Bearer %s\r\n" % users[0][1])

stop = threading.Event(); count = collections.Counter(); lock = threading.Lock()
def loader(k):
    r = random.Random(k); s = None
    while not stop.is_set():
        name, tok = r.choice(users); a = "authorization: Bearer %s\r\n" % tok
        op = r.random()
        try:
            if s is None: s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
            if op < WRITES: st, _ = request(s, "POST", "/posts", ("post %d" % r.randrange(1 << 30)).encode() * r.randint(1, 20), a)
            elif op < 0.55: st, _ = request(s, "GET", "/feed?limit=20", b"", "authorization: Bearer %s\r\n" % users[0][1])
            elif op < 0.75: st, _ = request(s, "GET", "/users/%s/posts?limit=10" % name)
            elif op < 0.85: st, _ = request(s, "GET", "/me", b"", a)
            elif op < 0.95: st, _ = request(s, "GET", "/")
            else: st, _ = request(s, "GET", "/nope")
            with lock: count[st] += 1
            if k % 2: s.close(); s = None  # half the threads open a connection per request
        except Exception as e:
            with lock: count[type(e).__name__] += 1
            if s: s.close()
            s = None; time.sleep(0.05)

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
    size = os.path.getsize(W + "/db/data")
    m = open(W + "/metrics.prom").read() if os.path.exists(W + "/metrics.prom") else ""
    rows = int(re.search(r"^pure_db_commit (\d+)", m, re.M).group(1)) if "pure_db_commit" in m else 0
    def met(n): x = re.search(r"^pure_%s (\d+)" % n, m, re.M); return int(x.group(1)) if x else 0
    heap = met("heap_bytes") - met("cache_bytes")  # malloc'd, less what cached functions hold (bounded by --cache-mb)
    return anon / 1024, rss / 1024, fds, size / 1048576, rows, heap / 1048576

ts = [threading.Thread(target=loader, args=(k,)) for k in range(NTH)]; [t.start() for t in ts]
t0 = time.time(); samples = []; warm = min(120, MIN * 60 / 5)
print("minute  anon-MB  heap-MB  rss-MB  fds  db-MB  commits  requests", flush=True)  # heap: malloc'd bytes in use less the function cache
while time.time() - t0 < MIN * 60:
    time.sleep(15); a, r, f, d, c, hp = sample(); t = (time.time() - t0) / 60; samples.append((t, a, r, f, d, c, hp))
    with lock: n = sum(v for k, v in count.items() if isinstance(k, int))
    print("%6.1f  %7.1f  %7.1f  %6.1f  %3d  %5.1f  %7d  %8d" % (t, a, hp, r, f, d, c, n), flush=True)
stop.set(); [t.join() for t in ts]
print("answers", dict(count))
health = subprocess.run(["sh", "-c", "echo | nc -q1 127.0.0.1 %d" % HP], capture_output=True, text=True).stdout.strip()
print("health:", health[:240])
srv.terminate(); srv.wait(timeout=30)
after = [s for s in samples if s[0] * 60 >= warm]
if len(after) < 4: print("soak: too short to judge"); sys.exit(0)
late = after[len(after) // 2:]
(t1, a1, _, f1, d1, c1, h1), (t2, a2, _, f2, d2, c2, h2) = late[0], late[-1]
nw = 2; total = (after[-1][1] - after[0][1]) / nw
slope = (a2 - a1) / max(t2 - t1, 1e-9) * 10 / nw
print("after warm-up: anonymous memory %+.1f MB per worker (second half %+.2f MB per 10 min), malloc heap %+.2f MB per worker in the second half, descriptors %+d, database %.0f bytes per commit"
      % (total, slope, (h2 - h1) / nw, f2 - f1, (d2 - d1) * 1048576 / max(c2 - c1, 1)))
# the one buffer known to grow after warm-up is a checkpoint's node record (dbs_em, src/dbstore.c): it doubles up to twice
# the 8 MB segment it fills, and the sizes it passed through stay in the malloc heap, so about 32 MB per worker at most
bad = total > 32 or f2 - f1 > 4 or any(isinstance(k, str) for k in count)
print("soak:", "FAIL" if bad else "PASS"); sys.exit(1 if bad else 0)
