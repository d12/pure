#!/usr/bin/env python3
# Grade one submission of an eval app against its hidden tests.
#   python3 evals/grade.py APP SUBMISSION [--json OUT] [--only NAME,...]
# Unseals evals/hidden.sealed into a temporary directory (or uses evals/hidden/ when it exists in plaintext),
# runs SUBMISSION/build once if present, then every hidden test of APP. Prints a JSON summary.
import argparse, importlib.util, json, os, re, shutil, subprocess, sys, tempfile, time, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import evalkit, seal

SKIP_DIRS = {".git", "target", "node_modules", "__pycache__", ".venv", "venv", "build", ".pure-cache", "dist", "data"}
CODE_EXT = {".pure", ".rs", ".py", ".js", ".mjs", ".ts", ".html", ".css", ".toml", ".sh", ""}

def loc(root):
    n = files = 0
    for d, dirs, fs in os.walk(root):
        dirs[:] = [x for x in dirs if x not in SKIP_DIRS and not x.startswith(".")]
        for f in fs:
            p = os.path.join(d, f)
            if os.path.splitext(f)[1] not in CODE_EXT or f in ("SPEC.md", "BRIEF.md") or os.path.getsize(p) > 1 << 20: continue
            try: t = open(p, encoding="utf-8").read()
            except (UnicodeDecodeError, OSError): continue
            files += 1; n += sum(1 for l in t.splitlines() if l.strip())
    return {"files": files, "lines": n}

def contaminated(root, canaries):
    hits = []
    for d, dirs, fs in os.walk(root):
        dirs[:] = [x for x in dirs if x not in ("target", "node_modules")]
        for f in fs:
            try: t = open(os.path.join(d, f), "rb").read()
            except OSError: continue
            hits += [os.path.relpath(os.path.join(d, f), root) for c in canaries if c.encode() in t]
    return hits

def spec_files(app):
    # A change app (apps/NAME-changes/changes.md) is graded on its base app's spec plus the changes.
    d = os.path.join(HERE, "apps", app)
    if os.path.exists(os.path.join(d, "changes.md")):
        return [os.path.join(HERE, "apps", app[:-len("-changes")], "spec.md"), os.path.join(d, "changes.md")]
    return [os.path.join(d, "spec.md")]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("app"); ap.add_argument("submission"); ap.add_argument("--json"); ap.add_argument("--only")
    a = ap.parse_args()
    sub = os.path.abspath(a.submission)
    hidden = os.path.join(HERE, "hidden")
    tmp = tempfile.mkdtemp(prefix="pure-eval-grade-")
    if not os.path.isdir(os.path.join(hidden, a.app)):
        seal.unseal(os.path.join(HERE, "hidden.sealed"), os.path.join(tmp, "hidden")); hidden = os.path.join(tmp, "hidden")
    out = {"app": a.app, "submission": sub, "build": None, "tests": [], "requirements": {}}
    out["contamination"] = contaminated(sub, ["EVAL-CANARY-7f3c2a91"])
    out["size"] = loc(sub)
    if os.path.exists(os.path.join(sub, "build")):
        t0 = time.time()
        try:
            p = subprocess.run([os.path.join(sub, "build")], cwd=sub, capture_output=True, timeout=600)
            out["build"] = {"code": p.returncode, "seconds": round(time.time() - t0, 1), "tail": p.stderr.decode("utf-8", "replace")[-2000:] if p.returncode else ""}
        except subprocess.TimeoutExpired:
            out["build"] = {"code": -1, "seconds": 600, "tail": "timeout"}
    reqs = list(dict.fromkeys(re.findall(r"Requirement: ([A-Z]+-\d+)", "".join(open(f).read() for f in spec_files(a.app)))))
    if not os.access(os.path.join(sub, "run"), os.X_OK):
        out["error"] = "no executable run"; tests = []
    else:
        evalkit.TESTS.clear()
        spec = importlib.util.spec_from_file_location("hidden_tests", os.path.join(hidden, a.app, "tests.py"))
        mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(mod)
        tests = list(evalkit.TESTS) + (mod.collect(sub, tmp) if hasattr(mod, "collect") else [])
    only = set((a.only or "").split(",")) - {""}
    for name, rq, fn in tests:
        if only and name not in only: continue
        scratch = tempfile.mkdtemp(dir=tmp); ctx = evalkit.Ctx(sub, scratch); t0 = time.time()
        try: fn(ctx); ok, detail = True, ""
        except AssertionError as e: ok, detail = False, str(e)[:600]
        except Exception as e: ok, detail = False, f"{type(e).__name__}: {e}"[:600]
        finally: ctx.cleanup()
        out["tests"].append({"name": name, "requirements": rq, "ok": ok, "seconds": round(time.time() - t0, 2), "detail": detail})
    for r in reqs:
        ts = [t for t in out["tests"] if r in t["requirements"]]
        out["requirements"][r] = bool(ts) and all(t["ok"] for t in ts)
    p = sum(t["ok"] for t in out["tests"])
    out["summary"] = {"tests_passed": p, "tests_total": len(tests) if not only else len(out["tests"]),
                      "requirements_met": sum(out["requirements"].values()), "requirements_total": len(reqs)}
    shutil.rmtree(tmp, ignore_errors=True)
    s = json.dumps(out, indent=1, ensure_ascii=False)
    if a.json: open(a.json, "w").write(s + "\n")
    print(s)

if __name__ == "__main__":
    main()
