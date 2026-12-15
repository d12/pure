#!/usr/bin/env python3
"""Memory per `pure serve --swap` (docs/deploy-aws.md, "Memory").  The feed app (examples/app/feed.pure) runs with 2
workers and a database under a light steady load from its own copy of its files; then N releases are swapped in, one
after another, each with new code, and every worker's memory is read after each swap:

  const   one constant changed in the app (ttl, inlined by its callers): the smallest real release
  lib     a library function many definitions inline (json.skip-ws) changed: every inlining caller is rebuilt
  both    the two above alternate
  none    no swap: the same load for as long (the control)

Code is never freed (a worker only appends to its code region; deploy/activate.sh restarts the server after
PURE_SWAPS_PER_RESTART swaps), so the growth per swap says how many swaps a node can take.  Columns: the code region's
bytes in use (code), private anonymous memory outside it (heap: malloc, arenas, tables), both summed over the workers.

    python3 tests/swapmem.py [N] [const|lib|both]     # default 100 both
Exit 1 if a swap is refused or a request fails.
"""
import os, sys, time, socket, subprocess, threading, random, json, collections, shutil, re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
N = int(sys.argv[1]) if len(sys.argv) > 1 else 100
KIND = sys.argv[2] if len(sys.argv) > 2 else "both"
W, PORT, HP = "/tmp/pure-swapmem", 9541, 9542
shutil.rmtree(W, ignore_errors=True); os.makedirs(W + "/app")
with open(W + "/session.key", "wb") as f: f.write(os.urandom(64))
load, seen = [], set()
def need(f):  # the file and everything its ; load: line names, dependencies first
    if f in seen: return
    seen.add(f)
    l = open(ROOT + "/" + f).readline()
    for g in (l[len("; load: "):].split() if l.startswith("; load: ") else []): need(g)
    if f not in load: load.append(f)
need("examples/app/feed.pure"); need("examples/app/client.pure")
FILES = []
for i, f in enumerate(load):
    p = "%s/app/%02d-%s" % (W, i, os.path.basename(f)); FILES.append(p)
    open(p, "w", newline="").write(open(ROOT + "/" + f, newline="").read().replace("; load:", "; was load:"))
APP, JSON = FILES[load.index("examples/app/feed.pure")], FILES[load.index("lib/json.pure")]
APP0, JSON0 = open(APP, newline="").read(), open(JSON, newline="").read()
C0, L0 = "(def ttl () 2592000000)", "(if (< i 0) -1 (let r (while j i (len s) r -1"
assert C0 in APP0 and L0 in JSON0
def release(k):  # release k: new code, same behaviour
    c = "const" if KIND == "const" or (KIND == "both" and k % 2) else "lib"
    if c == "const": open(APP, "w", newline="").write(APP0.replace(C0, "(def ttl () %d)" % (2592000000 + k)))
    else: open(JSON, "w", newline="").write(JSON0.replace(L0, "(if (< i (* %d 0)) -1 (let r (while j i (len s) r -1" % (k + 1)))
    return c
cmd = [ROOT + "/build/pure", "serve"] + FILES + ["main", "--frame", "live.framer", "--trap", "live.trap", "--push", "push", "--port", str(PORT),
       "--health-port", str(HP), "--db", W + "/db", "--workers", "2", "--key", "session=" + W + "/session.key", "--swap"]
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
def health():
    s = socket.create_connection(("127.0.0.1", HP), timeout=2); s.sendall(b"\n"); s.shutdown(socket.SHUT_WR); b = b""
    while True:
        k = s.recv(4096)
        if not k: break
        b += k
    s.close(); return b.decode()

for _ in range(300):
    try: call("GET", "/"); break
    except Exception:
        if srv.poll() is not None: raise SystemExit("FAIL: the server did not start: " + open(W + "/server.log").read())
        time.sleep(0.1)
users = []
for i in range(20):
    st, b = call("POST", "/signup", ("name=u%d&email=u%d%%40example.com&password=hunter2222" % (i, i)).encode(), "content-type: application/x-www-form-urlencoded\r\n")
    users.append(json.loads(b)["token"])
stop = threading.Event(); count = collections.Counter(); lock = threading.Lock()
def loader(k):
    r = random.Random(k); s = None
    while not stop.is_set():
        a = "authorization: Bearer %s\r\n" % r.choice(users); op = r.random()
        try:
            if s is None: s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
            if op < 0.2: st, _ = request(s, "POST", "/posts", b"post %d" % r.randrange(1 << 30), a)
            elif op < 0.6: st, _ = request(s, "GET", "/feed?limit=20", b"", a)
            elif op < 0.8: st, _ = request(s, "GET", "/me", b"", a)
            else: st, _ = request(s, "GET", "/")
            with lock: count[st] += 1
        except Exception as e:
            with lock: count[type(e).__name__] += 1
            if s: s.close()
            s = None
        time.sleep(0.002)

def pids():
    out = subprocess.run(["pgrep", "-P", str(srv.pid)], capture_output=True, text=True).stdout.split()
    return [srv.pid] + [int(p) for p in out]
def mem():  # (code, heap) in KB summed over the workers
    code = heap = 0
    for p in pids():
        try: sm = open("/proc/%d/smaps" % p).read()
        except FileNotFoundError: continue
        for blk in re.split(r"\n(?=[0-9a-f]+-[0-9a-f]+ )", sm):
            hd = blk.split("\n", 1)[0].split()
            an = int(re.search(r"^Anonymous:\s+(\d+)", blk, re.M).group(1))
            if hd[1] == "rwxp": code += an
            else: heap += an
    return code, heap
ts = [threading.Thread(target=loader, args=(k,)) for k in range(2)]; [t.start() for t in ts]
time.sleep(3); c0, h0 = mem(); rows = [(0, c0, h0, 0.0, "-")]
print("swap  kind   code-KB  heap-KB  ms", flush=True); print("%4d  %-5s  %7d  %7d" % (0, "-", c0, h0), flush=True)
bad = []
for k in range(1, N + 1):
    if KIND == "none": time.sleep(0.31); c, h = mem(); rows.append((k, c, h, 0.0, "none")); continue
    kind = release(k); want = subprocess.check_output([ROOT + "/build/pure", "version"] + FILES).decode().strip()
    t0 = time.time(); srv.send_signal(1)
    while True:
        h = health()
        if "version " + want in h and " swap ok" in h: break
        if " swap rejected" in h or time.time() - t0 > 20: bad.append("swap %d: %s" % (k, h[:300])); break
        time.sleep(0.002)
    ms = (time.time() - t0) * 1e3; time.sleep(0.3); c, h = mem(); rows.append((k, c, h, ms, kind))
    if k % 10 == 0 or k <= 3: print("%4d  %-5s  %7d  %7d  %.0f" % (k, kind, c, h, ms), flush=True)
    if bad: break
stop.set(); [t.join() for t in ts]
srv.terminate(); srv.wait(timeout=30)
for kind in ("const", "lib", "none"):
    d = [(rows[i][1] - rows[i - 1][1], rows[i][2] - rows[i - 1][2], rows[i][3]) for i in range(2, len(rows)) if rows[i][4] == kind]
    if d: print("%-5s swaps %3d: per swap, both workers: code %+.1f KB, heap %+.1f KB; %.0f ms to swap" % (kind, len(d), sum(x[0] for x in d) / len(d), sum(x[1] for x in d) / len(d), sum(x[2] for x in d) / len(d)))
print("total after %d swaps: code %+d KB, heap %+d KB" % (len(rows) - 1, rows[-1][1] - rows[0][1], rows[-1][2] - rows[0][2]))
print("answers", dict(count))
if any(isinstance(k, str) or k >= 500 for k in count): bad.append("failed requests %s" % dict(count))
print("\n".join(bad) or "swapmem: done"); sys.exit(1 if bad else 0)
