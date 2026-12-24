#!/usr/bin/env python3
"""The agent's verify step (docs/agent-loop.md): after an edit, everything whose verdict could have changed, and nothing else.

    python3 tools/verify.py [--only SUBSTR]... [--no-prove] [--no-browser] [--jobs N] [--prove-s S] [--dry] [--all]

Three kinds of check, each skipped when nothing it depends on changed since it last passed:
  tests   `pure test` on every example (Makefile's EXAMPLES, plus apps/excalidraw/test.pure).  Keyed by the binary
          and the contents of the files it loads; a file that did change reruns only the tests whose trace holds a
          changed definition (recorded results in $PURE_CACHE/tests), so a rerun costs a load (tens of ms).
  claims  `pure prove` on the same files, with make prove's rules (wrong-* refuted, bounded-* bounded or proved,
          the rest proved).  Same key; verdicts whose proof key is unchanged come from $PURE_CACHE/proofs.
  browser tests/*.cjs in Chromium.  Run under build/deptrace.so (LD_PRELOAD, Linux): every repository file the
          script's processes read, list or execute is recorded with its hash, and every `pure` they run records the
          Merkle hash of each definition it used (PURE_TRACE).  A script reruns only when one of those files or one of
          those definitions changed: an edit to a test, a claim, a comment or a function its page and server never use
          does not rerun it.  A failed script always reruns.  Without the tracer (macOS) every script runs.

Prints one JSON object on stdout: "ok", the counts per kind (ran, reused), and "failures", each with its kind, name,
file, line and detail (the failing value and why, the counterexample, the script's FAIL lines).  Claims still being
proved when --prove-s runs out are under "pending", and scripts that could not start (no playwright) under
"skipped": neither is a failure, but "ok" is true only when everything was checked and passed.  Progress goes to stderr with -v.
"""
import argparse, glob, hashlib, json, os, re, subprocess, sys, tempfile, threading, time
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, os.environ.get("PURE", "build/pure"))
TRACER = os.path.join(ROOT, "build/deptrace.so")
STATE = os.path.abspath(os.environ.get("PURE_VERIFY_STATE") or os.path.join(ROOT, "build/verify/state.json"))  # CI keeps it beside $PURE_CACHE
IGNORE = [os.path.join(ROOT, d) + "/" for d in (".git", ".pure-cache", "build/verify")] + \
    [os.path.abspath(d) + "/" for d in (os.environ.get("PURE_CACHE"), os.path.dirname(STATE)) if d and d != "off"]
lock = threading.Lock()
verbose = False


def fresh_build():
    """build/pure older than src/ (a pull, a merge, an edit to the compiler) gives verdicts about another compiler: make
    it first, its output on stderr.  A no-op make costs about 50 ms."""
    if "PURE" not in os.environ and os.path.exists(os.path.join(ROOT, "Makefile")) and \
            subprocess.run(["make", "-q", "build/pure"], cwd=ROOT, capture_output=True).returncode == 1:
        print("build/pure is older than its sources: make", file=sys.stderr, flush=True)
        subprocess.run(["make", "all"], cwd=ROOT, stdout=sys.stderr, check=True)


def log(*a):
    if verbose:
        print(*a, file=sys.stderr, flush=True)


def fhash(path, first_line=False):
    """a file's content hash; first_line: a .pure file that a traced pure loaded, whose definitions its block keys, so
    only its "; load:" line counts here (what build scripts read of it: head -1, sed -n 1p)"""
    try:
        if first_line:
            with open(path, "rb") as f:
                return "1:" + hashlib.blake2b(f.readline(), digest_size=16).hexdigest()
        if os.path.isdir(path):
            return "L" + hashlib.blake2b("\n".join(sorted(os.listdir(path))).encode(), digest_size=16).hexdigest()
        with open(path, "rb") as f:
            return hashlib.blake2b(f.read(), digest_size=16).hexdigest()
    except OSError:
        return "missing"


def loads(f):
    with open(os.path.join(ROOT, f)) as fh:
        m = re.match(r"; load: (.*)", fh.readline())
    return (m.group(1).split() if m else []) + [f]


def targets():
    pats = ["lib/*.pure", "framework/*.pure", "examples/*.pure", "examples/app/*.pure", "examples/demo/*.pure", "framework/examples/*.pure"]
    out = [f for p in pats for f in sorted(glob.glob(p, root_dir=ROOT))]
    return out + ["apps/excalidraw/test.pure"]


def where(s):
    m = re.search(r" \(([^()\s]+\.pure):(\d+)\)\s*$", s)
    return (m.group(1), int(m.group(2)), s[: m.start()]) if m else (None, None, s)


def run(cmd, timeout, env=None):
    try:
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout, env=env, errors="replace")
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired as e:
        out = e.stdout.decode(errors="replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        return None, out, ""


def load_error(target, out, err):
    msg = (err.strip() or out.strip()).splitlines()
    msg = msg[-1] if msg else "no output"
    m = re.match(r"(?:.*?: )?([^\s:]+\.pure):(\d+):\s*(.*)", msg)
    return {"kind": "load", "name": target, "file": m.group(1) if m else target, "line": int(m.group(2)) if m else None, "detail": msg[:2000]}


def do_tests(target, files):
    rc, out, err = run([PURE, "test", *files], 300)
    summ = re.search(r"^(\d+) tests, (\d+) failed", out, re.M)
    if not summ:
        return {"tests": 0, "failures": [load_error(target, out, err) if rc is not None else {"kind": "test", "name": target, "file": target, "line": None, "detail": "pure test ran past 300 s"}]}
    fails, cur = [], None
    for line in out.splitlines():
        if line.startswith("FAIL "):
            f, ln, rest = where(line[5:])
            name, _, val = rest.partition(" => ")
            cur = {"kind": "test", "name": name, "file": f, "line": ln, "detail": "=> " + val}
            fails.append(cur)
        elif cur is not None and line.startswith("  "):
            cur["detail"] += "\n" + line.strip()
        else:
            cur = None
    for x in fails:
        x["detail"] = x["detail"][:4000]
    return {"tests": int(summ.group(1)), "failures": fails}


VERDICTS = ["proved", "bounded", "REFUTED", "outside fragment", "unknown", "MISMATCH"]


def do_claims(target, files, secs):
    rc, out, err = run([PURE, "prove", *files], secs)
    claims, fails = 0, []
    for line in out.splitlines():
        m = re.match(r"(\S+)\s+(.*)", line)
        if not m:
            continue
        name, rest = m.groups()
        v = next((v for v in VERDICTS if rest.startswith(v)), None)
        if v is None:
            continue
        claims += 1
        ok = v == "REFUTED" if name.startswith("wrong-") else v in ("bounded", "proved") if name.startswith("bounded-") else v == "proved"
        if not ok:
            f, ln, rest = where(rest)
            rest = re.sub(r" \(\d+\.\d ms\)$", "", rest)
            fails.append({"kind": "claim", "name": name, "file": f, "line": ln, "detail": rest[:4000] + (" (wrong-* claims must be refuted)" if name.startswith("wrong-") else "")})
    if rc is None:
        return {"claims": claims, "failures": fails, "pending": True}
    if rc != 0 and not claims and not fails:
        return {"claims": 0, "failures": [load_error(target, out, err)]}
    return {"claims": claims, "failures": fails}


def parse_trace(path):
    """files: path -> hash, for repository files whose first event is a read, a listing or an exec (a file the run
    wrote first is its own output); blocks: [files, {file: hash}, {name: merkle}] for each pure run; ok: False when a
    pure run loaded a file outside the repository that the run did not write (nothing to check it against later)"""
    first, written, blocks, cur = {}, set(), [], None
    try:
        lines = open(path, errors="replace").read().splitlines()
    except OSError:
        lines = []
    for line in lines:
        k, _, p = line.partition(" ")
        if k == "P":
            cur = ([os.path.normpath(f) for f in p.split()], {})
        elif k == "D" and cur:
            n, _, h = p.rpartition(" ")
            cur[1][n] = h
        elif k == "E" and cur:
            blocks.append(cur)
            cur = None
        elif k in "RWXL":
            p = os.path.normpath(p)
            if k == "W":
                written.add(p)
            if p.startswith(ROOT + "/") and not any(p.startswith(i) for i in IGNORE):
                first.setdefault(p, k)
    ok, keep, loaded = True, [], set()
    for fs, defs in blocks:
        outside = [f for f in fs if not f.startswith(ROOT + "/")]
        if any(f not in written for f in outside):
            ok = False
        elif outside:  # a copy the script made and loaded: its repository files count whole (src copied from them is read too)
            for f in fs:
                if f.startswith(ROOT + "/"):
                    first.setdefault(f, "R")
        else:
            loaded.update(fs)
            keep.append([fs, {os.path.relpath(f, ROOT): fhash(f) for f in fs}, defs])
    files = {os.path.relpath(p, ROOT): fhash(p, p in loaded and p.endswith(".pure")) for p, k in first.items() if k != "W"}
    return files, keep, ok


merkle_cache = {}


def merkles(files):
    key = tuple(files)
    with lock:
        if key in merkle_cache:
            return merkle_cache[key]
    if not all(os.path.exists(f) for f in files):
        r = None
    else:
        rc, out, _ = run([PURE, "merkle", *files], 120)
        r = dict(l.rsplit(" ", 1) for l in out.splitlines() if " " in l) if rc == 0 else None
    with lock:
        merkle_cache[key] = r
    return r


def browser_stale(rec):
    """why the script must run again, or None"""
    for f, h in rec["files"].items():
        if fhash(os.path.join(ROOT, f), h.startswith("1:")) != h:
            return "changed: " + f
    for files, fh, defs in rec["blocks"]:
        if all(fhash(os.path.join(ROOT, f)) == h for f, h in fh.items()):
            continue  # the files it loaded are as they were
        now = merkles(files)
        if now is None:
            return "a file it loaded is gone or no longer loads"
        for n, h in defs.items():
            if now.get(n) != h:
                return "changed: definition " + n
    return None


def node_env():
    env = dict(os.environ)
    if "NODE_PATH" not in env:
        try:
            env["NODE_PATH"] = subprocess.run(["npm", "root", "-g"], capture_output=True, text=True).stdout.strip()
        except OSError:
            pass
    return env


def do_browser(script, env):
    fd, tr = tempfile.mkstemp(prefix="pure-trace-")
    os.close(fd)
    e = dict(env, PURE_TRACE=tr)
    traced = sys.platform.startswith("linux") and os.path.exists(TRACER)
    if traced:
        e["LD_PRELOAD"] = (TRACER + " " + e.get("LD_PRELOAD", "")).strip()
    t0 = time.time()
    rc, out, err = run(["node", script], 600, e)
    files, blocks, whole = parse_trace(tr) if traced else ({}, [], False)
    os.unlink(tr)
    traced = traced and whole and script in files  # the tracer saw node read the script, so it was in every process
    fails = [l for l in out.splitlines() if l.startswith("FAIL")]
    if rc and "Cannot find module 'playwright'" in err:
        return None, []
    if rc is None:
        fails.append("ran past 600 s")
    elif rc != 0 and not fails:
        fails.append("exit %d: %s" % (rc, (err.strip() or out.strip()).splitlines()[-1:] or ""))
    rec = {"ok": rc == 0 and not fails, "traced": traced, "files": files, "blocks": blocks, "secs": round(time.time() - t0, 2),
           "checks": sum(1 for l in out.splitlines() if l.startswith("ok"))}
    return rec, [{"kind": "browser", "name": script, "file": script, "line": None, "detail": l[:2000]} for l in fails]


def main():
    global verbose
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--only", action="append", default=[], help="only targets whose path contains this")
    ap.add_argument("--no-prove", action="store_true")
    ap.add_argument("--no-browser", action="store_true")
    ap.add_argument("--all", action="store_true", help="ignore recorded results (pure's own caches still apply)")
    ap.add_argument("--dry", action="store_true", help="say what would run, run nothing")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--prove-s", type=int, default=300, help="wall-clock limit per file's proofs")
    ap.add_argument("-v", action="store_true")
    a = ap.parse_args()
    verbose = a.v
    t0 = time.time()
    fresh_build()
    if not os.path.exists(PURE):
        sys.exit("no %s: run make first" % PURE)
    try:
        state = json.load(open(STATE))
    except (OSError, ValueError):
        state = {}
    if state.get("v") != 3:  # the record's format
        state = {"v": 3}
    bin_h = fhash(PURE)
    sel = lambda xs: [x for x in xs if not a.only or any(o in x for o in a.only)]
    pts = sel(targets())
    scripts = [] if a.no_browser else sel(sorted(glob.glob("tests/*.cjs", root_dir=ROOT)))
    report = {"tests": {"files": len(pts), "ran": 0, "reused": 0, "tests": 0},
              "claims": {"files": 0 if a.no_prove else len(pts), "ran": 0, "reused": 0, "claims": 0},
              "browser": {"scripts": len(scripts), "ran": 0, "reused": 0}}
    failures, pending, skipped, plan = [], [], [], []
    keys = {}
    for t in pts:
        files = loads(t)
        keys[t] = hashlib.blake2b((bin_h + "".join(fhash(os.path.join(ROOT, f)) for f in files)).encode(), digest_size=16).hexdigest()
        for kind in ["tests"] + ([] if a.no_prove else ["claims"]):
            r = state.get(kind + ":" + t)
            if not a.all and r and r["key"] == keys[t]:
                report[kind]["reused"] += 1
                report[kind][kind] += r["n"]
                failures += r["failures"]
            else:
                plan.append((kind, t, files))
    env = node_env()
    need = {tuple(b[0]) for s in scripts for r in state.get("browser:" + s, []) for b in r.get("blocks", [])
            if not all(fhash(os.path.join(ROOT, f)) == h for f, h in b[1].items())}
    with ThreadPoolExecutor(max_workers=a.jobs) as ex:  # each a load of the files as they are now (tens of ms)
        list(ex.map(lambda fs: merkles(list(fs)), need))
    for s in scripts:
        # the last few passing runs: an edit tried and taken back finds its earlier run still good
        whys = [browser_stale(r) for r in state.get("browser:" + s, [])] or ["never run"]
        why = "--all" if a.all else None if None in whys else whys[-1]
        if why:
            plan.append(("browser", s, why))
        else:
            report["browser"]["reused"] += 1
    if a.dry:
        print(json.dumps({"would_run": [{"kind": k, "target": t} | ({"why": x} if k == "browser" else {}) for k, t, x in plan],
                          "reused": {k: report[k]["reused"] for k in report}}, indent=1))
        return 0

    def save():
        os.makedirs(os.path.dirname(STATE), exist_ok=True)
        tmp = STATE + ".tmp"
        with open(tmp, "w") as f:
            json.dump(state, f)
        os.replace(tmp, STATE)

    def work(item):
        kind, t, x = item
        t1 = time.time()
        if kind == "tests":
            r = do_tests(t, x)
            rec = {"key": keys[t], "n": r["tests"], "failures": r["failures"]}
        elif kind == "claims":
            r = do_claims(t, x, a.prove_s)
            rec = None if r.get("pending") else {"key": keys[t], "n": r["claims"], "failures": r["failures"]}
            if r.get("pending"):
                pending.append({"kind": "claims", "name": t, "detail": "proofs ran past %d s (%d claims answered; verdicts so far are cached)" % (a.prove_s, r["claims"])})
        else:
            rec, fl = do_browser(t, env)
            r = {"failures": fl}
            if rec is None:
                skipped.append({"kind": "browser", "name": t, "detail": "no playwright for node (NODE_PATH): not run"})
        log("%-8s %-40s %.2f s %s" % (kind, t, time.time() - t1, "FAIL" if r["failures"] else "ok"))
        with lock:
            report[kind]["ran"] += 1
            if kind != "browser":
                report[kind][kind] += r.get("tests", r.get("claims", 0))
            failures.extend(r["failures"])
            if rec is not None:
                if kind != "browser":
                    state[kind + ":" + t] = rec
                elif rec is None:
                    pass
                elif rec["ok"] and rec["traced"]:
                    state[kind + ":" + t] = (state.get(kind + ":" + t, []) + [rec])[-4:]
                else:
                    state.pop(kind + ":" + t, None)
                save()

    order = {"tests": 0, "browser": 1, "claims": 2}
    plan.sort(key=lambda p: order[p[0]])
    # browser scripts each start a server and Chromium: at most half the jobs at once
    bsem = threading.Semaphore(max(1, a.jobs // 2))

    def guarded(item):
        if item[0] == "browser":
            with bsem:
                return work(item)
        return work(item)

    with ThreadPoolExecutor(max_workers=a.jobs) as ex:
        list(ex.map(guarded, plan))
    out = {"ok": not failures and not pending and not skipped, "seconds": round(time.time() - t0, 2), **report,
           "failures": failures, "pending": pending, "skipped": skipped}
    print(json.dumps(out, indent=1))
    return 0 if out["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
