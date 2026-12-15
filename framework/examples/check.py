#!/usr/bin/env python3
# The template for checking a server end to end (docs/lang-server.md): copy it next to your program, replace
# the cases at the bottom with one per spec example and rule, and run `python3 check.py`. It prints only failures.
#   - starts YOUR server (SERVER below; PORT and DATA_DIR in its environment) on a free port with a fresh DATA_DIR
#   - waits until the port answers, and fails with the server's own output if it exits first (a load error shows here)
#   - stops only the process group it started (never pkill: other servers on the machine are not yours)
#   - restart(kill=True) is SIGKILL + start on the same DATA_DIR, for durability rules
# As written it checks framework/examples/api.pure: python3 framework/examples/check.py
import json, os, signal, socket, subprocess, sys, tempfile, time, http.client

HERE = os.path.dirname(os.path.abspath(__file__))
PURE = os.path.join(HERE, "..", "..", "build", "pure")
SERVER = [PURE, "serve", os.path.join(HERE, "api.pure"), "main", "--frame", "frame", "--trap", "http.trap",
          "--db", "{DATA_DIR}/db", "--config-env", "--port", "{PORT}"]   # e.g. ["./run"] in a submission
ENV = {"ADMIN_TOKEN": "secret"}

fails, n, proc, port, data = [], 0, None, 0, tempfile.mkdtemp(prefix="check-")

def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p

def start():
    global proc, port
    port = free_port()
    cmd = [a.replace("{PORT}", str(port)).replace("{DATA_DIR}", data) for a in SERVER]
    env = dict(os.environ, PORT=str(port), DATA_DIR=data, PURE_CACHE=os.path.join(data, ".cache"), **ENV)
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    for _ in range(300):
        if proc.poll() is not None: sys.exit("server exited before listening:\n" + proc.stdout.read().decode(errors="replace"))
        try: socket.create_connection(("127.0.0.1", port), 0.1).close(); return
        except OSError: time.sleep(0.05)
    stop(); sys.exit("server did not listen within 15 s")

def stop(sig=signal.SIGTERM):
    if proc and proc.poll() is None:
        os.killpg(proc.pid, sig)
        try: proc.wait(10)
        except subprocess.TimeoutExpired: os.killpg(proc.pid, signal.SIGKILL); proc.wait()

def restart(kill=False): stop(signal.SIGKILL if kill else signal.SIGTERM); start()

def req(method, path, body=None, headers=None):
    """One request. body: a dict/list (sent as JSON), str or bytes. Returns (status, headers dict lower-case, parsed JSON or raw bytes)."""
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    if body is not None and not isinstance(body, (str, bytes)): body = json.dumps(body)
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse(); raw = r.read(); h = {k.lower(): v for k, v in r.getheaders()}; c.close()
    try: return r.status, h, json.loads(raw) if raw else None
    except ValueError: return r.status, h, raw

def check(name, got, want):
    """want: a value (equal); a dict matches any dict holding those members (recursively); a tuple matches elementwise."""
    global n; n += 1
    def sub(g, w):
        if isinstance(w, dict): return isinstance(g, dict) and all(k in g and sub(g[k], v) for k, v in w.items())
        if isinstance(w, tuple): return isinstance(g, tuple) and len(g) == len(w) and all(map(sub, g, w))
        return g == w
    if not sub(got, want): fails.append(name); print(f"FAIL {name}\n  want {want!r}\n  got  {got!r}")

# ---- replace from here: your cases (keep start/stop/req/check above and the __main__ block below) ----
def cases():
    auth = {"Authorization": "Bearer secret"}
    st, h, b = req("POST", "/notes", {"title": "hi"}, auth)
    check("create", (st, b), (201, {"title": "hi", "version": 1}))
    check("create headers", (h.get("location"), h.get("etag")), ("/notes/1", '"1"'))
    check("read", req("GET", "/notes/1")[::2], (200, {"id": 1}))
    check("unknown", req("GET", "/notes/9")[::2], (404, {"error": {"code": "not_found"}}))
    check("no auth", req("POST", "/notes", {"title": "x"})[0], 401)
    check("if-match", req("PATCH", "/notes/1", {"title": "b"}, dict(auth, **{"If-Match": '"7"'}))[0], 412)
    restart(kill=True)
    check("survives SIGKILL", req("GET", "/notes/1")[::2], (200, {"title": "hi"}))

# ---- end of your cases ----
if __name__ == "__main__":
    start()
    try: cases()
    finally: stop()
    print(f"{n - len(fails)}/{n} passed" + (f"; failed: {', '.join(fails)}" if fails else ""))
    sys.exit(1 if fails else 0)
