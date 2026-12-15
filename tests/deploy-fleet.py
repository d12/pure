#!/usr/bin/env python3
"""deploy/fleet.sh, publish.sh, fetch.sh, activate.sh and rollback.sh against a fake aws CLI (docs/deploy-aws.md).

Two "instances" on this machine, each a pure serve --swap with its own release directory, history and health port; the
fake aws keeps S3 in a directory and runs SSM commands here with that instance's settings (no systemd either: a fake
systemctl runs the takeover).  Checks:

  1. fleet.sh of release B (one file changed from A): the store receives only that file; the canary, then the other
     server, swap to B; both answer B; the live pointer says B.
  2. A release whose tests fail publishes nothing and changes no server.
  3. fleet.sh --rollback A: both servers answer A again, with nothing downloaded (the files are on each node).
  4. A release that adds a file: fetch downloads only the new file; each server moves by takeover.

    python3 tests/deploy-fleet.py
"""
import os, sys, json, time, shutil, hashlib, subprocess, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W = "/tmp/pure-fleet"; shutil.rmtree(W, ignore_errors=True); os.makedirs(W + "/bin"); os.makedirs(W + "/s3")
PURE = ROOT + "/build/pure"
NODES = {"i-0a": (9551, 9561), "i-0b": (9552, 9562)}
fails = []
def check(c, what):
    print(("ok   " if c else "FAIL ") + what)
    if not c: fails.append(what)

# ---- the fake aws CLI
open(W + "/bin/aws", "w").write(r'''#!/usr/bin/env python3
import sys, os, json, shutil, subprocess, itertools
W = %r; NODES = %r; a = [x for x in sys.argv[1:] if x != "--only-show-errors"]
def opt(n, d=None): return a[a.index(n) + 1] if n in a else d
def local(u): return os.path.join(W, "s3", u[5:])
log = open(W + "/aws.log", "a"); log.write(" ".join(a) + "\n"); log.close()
if a[:2] == ["s3", "cp"]:
    src, dst = a[2], a[3]
    data = sys.stdin.buffer.read() if src == "-" else open(local(src) if src.startswith("s3://") else src, "rb").read() if (not src.startswith("s3://") or os.path.exists(local(src))) else None
    if data is None: sys.stderr.write("fatal error: An error occurred (404) when calling the HeadObject operation: Not Found\n"); sys.exit(1)
    if dst == "-": sys.stdout.buffer.write(data)
    else:
        p = local(dst) if dst.startswith("s3://") else dst; os.makedirs(os.path.dirname(p) or ".", exist_ok=True); open(p, "wb").write(data)
elif a[:2] == ["s3api", "head-object"]:
    sys.exit(0 if os.path.exists(os.path.join(W, "s3", opt("--bucket"), opt("--key"))) else 255)
elif a[:2] == ["ec2", "describe-instances"]:
    print("\t".join(sorted(NODES)))
elif a[:2] == ["ssm", "send-command"]:
    i = a.index("--instance-ids"); ids = list(itertools.takewhile(lambda x: not x.startswith("--"), a[i + 1:]))
    cmd = opt("--parameters")[len('commands=["'):-2]; cid = "c%%d" %% len(os.listdir(W + "/ssm")) if os.path.isdir(W + "/ssm") else "c0"
    os.makedirs(W + "/ssm/" + cid)
    for n in ids:
        d = W + "/" + n; env = dict(os.environ, PATH=d + "/bin:" + os.environ["PATH"], PURE_APP_LINK=d + "/app", PURE_RELEASES=d + "/releases",
            PURE_FILES=d + "/files", PURE_HISTORY=d + "/history", PURE_SERVE_ENV=d + "/env", PURE_PID_FILE=d + "/db/serve.pid", PURE=%r)
        r = subprocess.run(["sh", "-c", cmd], env=env, capture_output=True, text=True)
        json.dump({"Status": "Success" if r.returncode == 0 else "Failed", "StandardOutputContent": r.stdout, "StandardErrorContent": r.stderr}, open(W + "/ssm/%%s/%%s" %% (cid, n), "w"))
    print(cid)
elif a[:2] == ["ssm", "get-command-invocation"]:
    r = json.load(open(W + "/ssm/%%s/%%s" %% (opt("--command-id"), opt("--instance-id"))))
    q = opt("--query")
    print(r[q])
else:
    sys.stderr.write("fake aws: unknown call %%s\n" %% a); sys.exit(2)
''' % (W, NODES, PURE))
os.chmod(W + "/bin/aws", 0o755)

# ---- releases
src = open(ROOT + "/framework/examples/web.pure", newline="").read()
def release(name, body, extra=None):
    d = W + "/rel-" + name; os.makedirs(d)
    for f in ("lib/bytes.pure", "framework/http.pure"): open(d + "/" + os.path.basename(f), "w", newline="").write(open(ROOT + "/" + f, newline="").read().replace("; load:", "; was load:"))
    open(d + "/web.pure", "w", newline="").write(body.replace("; load:", "; was load:"))
    if extra: open(d + "/zz.pure", "w").write(extra)
    os.makedirs(d + "/ui"); open(d + "/ui/app.js", "w").write("// the front end\n")
    return d
def version(d): return subprocess.check_output([PURE, "version"] + sorted(d + "/" + f for f in os.listdir(d) if f.endswith(".pure"))).decode().strip()
A = release("A", src); B = release("B", src.replace('"Welcome to Pure\\n"', '"Welcome to Pure, B\\n"'))
BAD = release("BAD", src + '\n(test bad-test (== 1 2))\n')
D = release("D", src, "(def zz.extra () int 7)\n(test zz-extra (== (zz.extra) 7))\n")
VA, VB, VD = version(A), version(B), version(D)

# ---- the nodes: each starts on A, staged by hand (as install.sh does), and serves with --swap
procs = []
for n, (port, hp) in NODES.items():
    d = W + "/" + n; os.makedirs(d + "/bin"); os.makedirs(d + "/releases")
    shutil.copytree(A, d + "/releases/" + VA); os.symlink(d + "/releases/" + VA, d + "/app"); os.makedirs(d + "/files")
    for dp, _, fs in os.walk(A):  # what fetch.sh would have stored for A
        for f in fs: b = open(os.path.join(dp, f), "rb").read(); open(d + "/files/" + hashlib.sha256(b).hexdigest(), "wb").write(b)
    open(d + "/env", "w").write("PURE_HEALTH_PORT=%d\n" % hp)
    serve = [PURE, "serve"] + [d + "/app/" + f for f in sorted(os.listdir(A)) if f.endswith(".pure")]
    open(d + "/serve.sh", "w").write("#!/bin/sh\nexec %s serve %s/app/*.pure main --frame http.framer --trap http.trap --db %s/db --workers 2 --port %d --health-port %d --swap --files ui=%s/app/ui \"$@\"\n" % (PURE, d, d, port, hp, d))
    os.chmod(d + "/serve.sh", 0o755)
    open(d + "/bin/systemctl", "w").write("#!/bin/sh\n[ \"$1\" = reload ] && exec %s/serve.sh --takeover >>%s/serve.log 2>&1\nexit 1\n" % (d, d)); os.chmod(d + "/bin/systemctl", 0o755)
    procs.append(subprocess.Popen(["setsid", d + "/serve.sh"], stdout=open(d + "/serve.log", "a"), stderr=subprocess.STDOUT))
def get(port):
    for _ in range(100):
        try: return urllib.request.urlopen("http://127.0.0.1:%d/" % port, timeout=2).read().decode()
        except OSError: time.sleep(0.05)
    return "(no answer)"
for port, _ in NODES.values(): get(port)

env = dict(os.environ, PATH=W + "/bin:" + os.environ["PATH"], PURE=PURE, PURE_NODE_DEPLOY=ROOT + "/deploy", PURE_CANARY_S="1")
def fleet(*args):
    open(W + "/aws.log", "a").write("---\n")
    r = subprocess.run(["sh", ROOT + "/deploy/fleet.sh"] + list(args), env=env, capture_output=True, text=True, cwd=ROOT)
    calls = open(W + "/aws.log").read().split("---\n")[-1].splitlines(); return r, calls
def uploads(calls): return [c for c in calls if c.startswith("s3 cp ") and c.split()[-1].startswith("s3://") and "/files/" in c.split()[-1]]
def downloads(calls): return [c for c in calls if c.startswith("s3 cp s3://") and "/files/" in c.split()[2] and not c.split()[-1].startswith("s3://")]
def answers(): return [get(p).strip() for p, _ in NODES.values()]
def live(): return open(W + "/s3/bucket/pure/live").read().strip() if os.path.exists(W + "/s3/bucket/pure/live") else ""

r, calls = fleet(A, "s3://bucket/pure"); check(r.returncode == 0 and live() == VA, "A published and live (already running): %d files uploaded" % len(uploads(calls)))
r, calls = fleet(B, "s3://bucket/pure")
check(len(downloads(calls)) == 2, "each node downloaded only the changed file (%d downloads)" % len(downloads(calls)))
check(r.returncode == 0, "fleet.sh B exits 0" + ("" if r.returncode == 0 else ": " + r.stderr))
check(len(uploads(calls)) == 1, "B sent 1 file to the store (the changed one), not %d" % len(uploads(calls)))
check(answers() == ["Welcome to Pure, B"] * 2, "both servers answer B: %s" % answers())
check(live() == VB, "the live pointer is B")
check("by swap" in r.stderr and "by takeover" not in r.stderr, "both moved by swap")
check(r.stderr.index("canary i-0a") < r.stderr.index("1 more servers"), "the canary went first")
r, calls = fleet(BAD, "s3://bucket/pure")
check(r.returncode != 0 and not uploads(calls) and live() == VB and answers() == ["Welcome to Pure, B"] * 2, "a release whose tests fail publishes nothing and changes nothing")
r, calls = fleet("--rollback", VA, "s3://bucket/pure")
check(r.returncode == 0 and answers() == ["Welcome to Pure"] * 2 and live() == VA, "fleet --rollback A: both answer A, live is A")
check(not downloads(calls), "the rollback downloaded nothing")
r, calls = fleet(D, "s3://bucket/pure")
check(r.returncode == 0 and live() == VD and r.stderr.count("by takeover") == 2, "D (a file added) is live by takeover on both")
check(len(uploads(calls)) == 1 and len(downloads(calls)) == 2, "D sent 1 file and each node downloaded 1 (%d downloads)" % len(downloads(calls)))
if fails: print(r.stderr)
for n, (port, hp) in NODES.items():
    try: pid = int(open(W + "/" + n + "/db/serve.pid").read()); os.kill(pid, 15)
    except Exception: pass
sys.exit(1 if fails else 0)
