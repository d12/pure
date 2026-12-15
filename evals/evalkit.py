# Helpers for the hidden evaluation tests (evals/hidden/*/tests.py): black-box calls of a submission's `run`,
# a server under PORT/DATA_DIR, and HTTP requests. Kept outside the sealed archive: it says nothing about the cases.
import json, os, signal, socket, subprocess, tempfile, time, http.client, shutil

TESTS = []

def test(*reqs):
    def wrap(fn):
        TESTS.append((fn.__name__, list(reqs), fn)); return fn
    return wrap

def eq(got, want, what="value"):
    if got != want:
        raise AssertionError(f"{what}: want {want!r}, got {got!r}")

class Result:
    def __init__(s, code, out, err): s.code, s.out, s.err = code, out, err

class Ctx:
    def __init__(s, submission, scratch):
        s.root = os.path.abspath(submission); s.run = os.path.join(s.root, "run"); s.scratch = scratch; s._n = 0; s.servers = []
    def tmpdir(s):
        s._n += 1; d = os.path.join(s.scratch, f"t{s._n}"); os.makedirs(d); return d
    def call(s, argv, cwd=None, stdin=b"", timeout=10):
        try:
            p = subprocess.run(argv, cwd=cwd or s.tmpdir(), input=stdin, capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            raise AssertionError(f"timed out after {timeout} s: {argv[1:]}")
        return Result(p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace"))
    def server(s, data_dir=None, env=None, run=None):
        srv = Server(run or s.run, data_dir or s.tmpdir(), s.scratch, env); s.servers.append(srv); srv.start(); return srv
    def cleanup(s):
        for srv in s.servers: srv.stop(signal.SIGKILL)

def free_port():
    with socket.socket() as so:
        so.bind(("127.0.0.1", 0)); return so.getsockname()[1]

class Resp:
    def __init__(s, status, headers, body):
        s.status, s.headers, s.raw = status, {k.lower(): v for k, v in headers}, body
        try: s.json = json.loads(body) if body else None
        except ValueError: s.json = "<not json>"

class Server:
    def __init__(s, run, data_dir, scratch, env=None):
        s.runpath, s.data_dir, s.scratch, s.p, s.env = run, data_dir, scratch, None, env or {}
    def start(s, wait=15):
        s.port = free_port()
        env = dict(os.environ, PORT=str(s.port), DATA_DIR=s.data_dir, **s.env)
        s.log = open(os.path.join(s.scratch, f"server-{s.port}.log"), "wb")
        s.p = subprocess.Popen([s.runpath], cwd=s.scratch, env=env, stdout=s.log, stderr=subprocess.STDOUT, start_new_session=True)
        t0 = time.time()
        while time.time() - t0 < wait:
            if s.p.poll() is not None: raise AssertionError(f"server exited with status {s.p.returncode} on start")
            try:
                with socket.create_connection(("127.0.0.1", s.port), timeout=0.5): return s
            except OSError: time.sleep(0.05)
        raise AssertionError(f"server did not listen within {wait} s")
    def stop(s, sig=signal.SIGTERM):
        if s.p and s.p.poll() is None:
            try: os.killpg(s.p.pid, sig)
            except ProcessLookupError: pass
            try: s.p.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(s.p.pid, signal.SIGKILL); s.p.wait()
        s.p = None
    def restart(s, sig=signal.SIGTERM):
        s.stop(sig); return s.start()
    @property
    def url(s): return f"http://127.0.0.1:{s.port}"
    def req(s, method, path, body=None, headers=None, raw=None, timeout=5):
        c = http.client.HTTPConnection("127.0.0.1", s.port, timeout=timeout)
        h = dict(headers or {})
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        if data is not None and "Content-Type" not in h: h["Content-Type"] = "application/json"
        try:
            c.request(method, path, body=data, headers=h); r = c.getresponse(); b = r.read()
            return Resp(r.status, r.getheaders(), b)
        except (OSError, http.client.HTTPException) as e:
            raise AssertionError(f"{method} {path}: {type(e).__name__} {e}")
        finally: c.close()
