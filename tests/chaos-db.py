#!/usr/bin/env python3
"""Chaos test of the networked database (docs/db-server.md, docs/deploy.md): a 3-member cluster, an application
server on a local copy, inserts from 8 keep-alive connections, and a fault every few seconds:

  kill9-primary     kill -9 the primary, restart it 2 s later
  stop-primary      SIGSTOP the primary for 3 s (a primary that hangs, then comes back)
  cut-primary       iptables: the primary loses the other members for 4 s but still reaches the application
                    server (the split-brain case: it must stop answering, never let two primaries commit)
  cut-follower      a follower loses the others for 3 s
  kill9-follower    kill -9 a follower, restart it 1 s later
  kill9-app-worker  kill -9 one application worker: the server exits 70 and is started again (as systemd would)

Then everything heals and the checks run: every acknowledged insert is read back through the application server; the
rows stored exceed the acknowledged ones by at most the inserts whose outcome was unknown; and the three members,
stopped, hold the same commit and the same rows.  Needs root (iptables) and Linux; members on 127.0.0.11-13.

    python3 tests/chaos-db.py [SECONDS] [SEED]        # default 60 s, seed from the clock
"""
import os, random, signal, socket, subprocess, sys, threading, time, collections, re, shutil, struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, "build", "pure")
SECS = float(sys.argv[1]) if len(sys.argv) > 1 else 60
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else int(time.time())
W = "/tmp/pure-chaos"
MEM = ["127.0.0.11:9311", "127.0.0.12:9312", "127.0.0.13:9313"]
LIST = ",".join(MEM)
APP_PORT = 9301
APP = [PURE, "serve", "lib/bytes.pure", "framework/http.pure", "examples/db.pure", "main", "--frame", "http.framer",
       "--trap", "http.trap", "--db", W + "/app", "--primary", LIST, "--workers", "2", "--port", str(APP_PORT), "--drain-ms", "3000"]
rng = random.Random(SEED)
procs = {}

def log(*a): print("[%6.1f]" % (time.time() - T0), *a, flush=True)
def member_cmd(i):
    ip, port = MEM[i].split(":")
    return [PURE, "db", "serve", "--db", "%s/m%d" % (W, i), "--cluster", LIST, "--self", MEM[i], "--bind", ip, "--port", port, "--failover-ms", "1000"]
def start(name, cmd):
    f = open("%s/%s.log" % (W, name), "a")
    procs[name] = subprocess.Popen(cmd, cwd=ROOT, stdout=f, stderr=f, start_new_session=True)
def member_log(i): return open("%s/m%d.log" % (W, i)).read()
def primary():
    """the live member whose latest role line says it is the primary, at the highest term"""
    best, bt = None, -1
    for i in range(3):
        if procs["m%d" % i].poll() is not None: continue
        roles = re.findall(r"is the primary at term (\d+)|no longer the primary|follows the primary at term \d+", member_log(i))
        lines = re.findall(r"(is the primary at term \d+|no longer the primary|follows the primary at term \d+)", member_log(i))
        if lines and lines[-1].startswith("is the primary") and int(roles[-1]) > bt: best, bt = i, int(roles[-1])
    return best
def ipt(*a): subprocess.run(["iptables"] + list(a), check=True)
def cut(i):
    me = MEM[i].split(":")[0]
    for j in range(3):
        if j == i: continue
        o = MEM[j].split(":")[0]
        ipt("-A", "PURECHAOS", "-s", me, "-d", o, "-j", "DROP"); ipt("-A", "PURECHAOS", "-s", o, "-d", me, "-j", "DROP")
def heal(): ipt("-F", "PURECHAOS")

# ---- load: POST /users on keep-alive connections; every 201's id is acknowledged
acked, unknown, errs, lock, stop = [], [0], collections.Counter(), threading.Lock(), threading.Event()
def request(s, data):
    s.sendall(data); buf = b""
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
def loader():
    s = None
    while not stop.is_set():
        sent = False
        try:
            if s is None: s = socket.create_connection(("127.0.0.1", APP_PORT), timeout=10)
            sent = True; st, b = request(s, b"POST /users HTTP/1.1\r\nhost: x\r\ncontent-length: 1\r\n\r\nu")
            with lock:
                if st == 201: acked.append(int(b))
                else: errs["status %d" % st] += 1; unknown[0] += 1  # a trap may follow a commit whose answer was lost
        except Exception as e:
            with lock:
                errs[type(e).__name__] += 1
                if sent and not isinstance(e, ConnectionRefusedError): unknown[0] += 1
            if s: s.close()
            s = None; time.sleep(0.05)

def get(path, tries=50):
    for _ in range(tries):
        try:
            s = socket.create_connection(("127.0.0.1", APP_PORT), timeout=10)
            r = request(s, b"GET " + path.encode() + b" HTTP/1.1\r\nhost: x\r\n\r\n"); s.close(); return r
        except Exception: time.sleep(0.2)
    raise SystemExit("the application server does not answer")

def main():
    global T0
    if os.geteuid() != 0: raise SystemExit("needs root for iptables")
    shutil.rmtree(W, ignore_errors=True); os.makedirs(W)
    subprocess.run(["iptables", "-N", "PURECHAOS"], stderr=subprocess.DEVNULL); heal()
    if subprocess.run(["iptables", "-C", "INPUT", "-j", "PURECHAOS"], stderr=subprocess.DEVNULL).returncode: ipt("-I", "INPUT", "-j", "PURECHAOS")
    T0 = time.time(); log("seed", SEED, "for", SECS, "s")
    try:
        for i in range(3): start("m%d" % i, member_cmd(i))
        while primary() is None: time.sleep(0.1)
        start("app", APP); get("/users/1")
        ts = [threading.Thread(target=loader) for _ in range(8)]; [t.start() for t in ts]
        faults = collections.Counter(); end = time.time() + SECS
        while time.time() < end:
            time.sleep(2)
            if procs["app"].poll() is not None: log("app server exited", procs["app"].returncode, "; starting it again"); start("app", APP)
            p = primary(); f = rng.choice(["kill9-primary", "stop-primary", "cut-primary", "cut-follower", "kill9-follower", "kill9-app-worker"])
            if p is None: log("no primary yet"); continue
            fo = rng.choice([i for i in range(3) if i != p]); faults[f] += 1; log(f, "primary", MEM[p], "follower", MEM[fo], "acked", len(acked))
            if f == "kill9-primary": procs["m%d" % p].kill(); procs["m%d" % p].wait(); time.sleep(2); start("m%d" % p, member_cmd(p))
            elif f == "stop-primary": procs["m%d" % p].send_signal(signal.SIGSTOP); time.sleep(3); procs["m%d" % p].send_signal(signal.SIGCONT)
            elif f == "cut-primary": cut(p); time.sleep(4); heal()
            elif f == "cut-follower": cut(fo); time.sleep(3); heal()
            elif f == "kill9-follower": procs["m%d" % fo].kill(); procs["m%d" % fo].wait(); time.sleep(1); start("m%d" % fo, member_cmd(fo))
            elif f == "kill9-app-worker":
                kids = subprocess.run(["pgrep", "-P", str(procs["app"].pid)], capture_output=True, text=True).stdout.split()
                if kids: os.kill(int(kids[0]), signal.SIGKILL)
                try: procs["app"].wait(timeout=30)  # a worker blocked waiting for its copy gives up after 10 s
                except subprocess.TimeoutExpired: log("FAIL: the application server did not exit"); procs["app"].kill(); procs["app"].wait()
                log("app server exited", procs["app"].returncode); start("app", APP)
        heal(); time.sleep(3); stop.set(); [t.join() for t in ts]
        log("faults", dict(faults)); log("acked", len(acked), "unknown outcome", unknown[0], "errors", dict(errs))
        # every acknowledged insert reads back (reads are linearizable through the application server)
        missing = [i for i in acked if get("/users/%d" % i)[0] != 200]
        st, b = get("/users"); stored = int(b) if st == 200 else -1
        log("stored", stored, "missing acknowledged", len(missing))
        ok = not missing and len(acked) <= stored <= len(acked) + unknown[0]
        procs["app"].send_signal(signal.SIGTERM); procs["app"].wait(timeout=10)
        # members agree: stop them, then count each one's rows and compare commits
        time.sleep(1)
        for i in range(3): procs["m%d" % i].send_signal(signal.SIGTERM)
        for i in range(3): procs["m%d" % i].wait(timeout=20)
        rows, commits = [], []
        for i in range(3):
            q = subprocess.run([PURE, "query", "lib/bytes.pure", "framework/http.pure", "examples/db.pure", "--db", "%s/m%d" % (W, i), "(count-users d)"], cwd=ROOT, capture_output=True, text=True)
            rows.append(q.stdout.strip()); c = re.findall(r"stopped at commit (\d+)", member_log(i)); commits.append(c[-1] if c else "?")
        log("members' rows", rows, "commits", commits)
        ok = ok and len(set(rows)) == 1 and len(set(commits)) == 1 and rows[0] == str(stored)
        print("chaos-db:", "PASS" if ok else "FAIL", "(seed %d)" % SEED); return 0 if ok else 1
    finally:
        stop.set()
        for p in procs.values():
            if p.poll() is None:
                try: os.kill(p.pid, signal.SIGCONT); p.kill()
                except ProcessLookupError: pass
        subprocess.run(["iptables", "-D", "INPUT", "-j", "PURECHAOS"], stderr=subprocess.DEVNULL)
        subprocess.run(["iptables", "-F", "PURECHAOS"], stderr=subprocess.DEVNULL); subprocess.run(["iptables", "-X", "PURECHAOS"], stderr=subprocess.DEVNULL)

if __name__ == "__main__": sys.exit(main())
