#!/usr/bin/env python3
"""The paren-slip eval (evals/parens/README.md).

  run.py toolchain --name V [--patch DIR]      ROOT/tc-V: this checkout's committed tree (git archive, no evals/), built, with
                                               build/pure replaced by shim.sh (logs every call to ROOT/logs/V.log);
                                               --patch DIR copies DIR's files over the tree first (a variant)
  run.py prepare --name R --tc V --probe P --runs N   ROOT/runs/R-1..N: a git repo with probe P (edit/, write/) for toolchain V; prints briefs as JSON
  run.py grade --name R --tc V --probe P --hidden DIR   per run (DIR: evals/hidden/parens-edit or -write after seal.py unseal): each commit T1..T8 graded by DIR/hN.pure, plus the paren errors in the log
ROOT is --root (default /tmp/parens-eval)."""
import argparse, json, os, re, shutil, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); REPO = os.path.dirname(os.path.dirname(HERE))
PAREN = re.compile(r"missing a close paren|unclosed \(|unexpected \)|hint: (add|remove)|fix-parens|\) (short|over)|takes \d+, given|takes at least|in pairs, then|indented as if")
def sh(*a, **k): return subprocess.run(a, check=True, capture_output=True, text=True, **k).stdout

def toolchain(a):
    tc = os.path.join(a.root, "tc-" + a.name); os.makedirs(os.path.join(a.root, "logs"), exist_ok=True)
    if os.path.exists(tc): shutil.rmtree(tc)
    os.makedirs(tc); tar = subprocess.run(["git", "-C", REPO, "archive", "HEAD"], check=True, capture_output=True).stdout
    subprocess.run(["tar", "x", "-C", tc], input=tar, check=True)
    for d in ("evals", ".claude"): shutil.rmtree(os.path.join(tc, d), ignore_errors=True)
    if a.patch: shutil.copytree(a.patch, tc, dirs_exist_ok=True)
    if os.path.isdir(os.path.join(REPO, "build", "aws-lc")): shutil.copytree(os.path.join(REPO, "build", "aws-lc"), os.path.join(tc, "build", "aws-lc"), symlinks=True)
    subprocess.run(["make", "-C", tc, "-j4"], check=True, capture_output=True)
    b = os.path.join(tc, "build"); os.rename(os.path.join(b, "pure"), os.path.join(b, "pure.real"))
    log = os.path.join(a.root, "logs", a.name + ".log"); open(log, "a").close()
    shim = "shim-pr.sh" if os.path.exists(os.path.join(tc, "tools", "prs.py")) else "shim.sh"
    open(os.path.join(b, "pure"), "w").write(open(os.path.join(HERE, shim)).read().replace("@LOG@", log)); os.chmod(os.path.join(b, "pure"), 0o755)
    print(tc)

def probe(a): d = os.path.join(HERE, a.probe); return d, json.load(open(os.path.join(d, "probe.json")))
def prepare(a):
    tc = os.path.join(a.root, "tc-" + a.tc); jobs = []; d, pj = probe(a); f = pj["file"]
    src = pj["variants"].get(a.tc, f); tasks = "TASKS.md"
    if src.endswith(".pr"): f = f[:-5] + ".pr"; tasks = "TASKS.pr.md"
    brief = open(os.path.join(HERE, "brief.md")).read().replace("{FILE}", f)
    for k in range(1, a.runs + 1):
        w = os.path.join(a.root, "runs", f"{a.name}-{k}")
        if os.path.exists(w): shutil.rmtree(w)
        os.makedirs(w); shutil.copy(os.path.join(d, src), os.path.join(w, f)); shutil.copy(os.path.join(d, tasks), os.path.join(w, "TASKS.md"))
        sh("git", "init", "-q", "-b", "main", cwd=w); sh("git", "add", "-A", cwd=w)
        sh("git", "-c", "user.name=eval", "-c", "user.email=eval@example.com", "commit", "-qm", "base", cwd=w)
        jobs.append({"work": w, "brief": brief.replace("{WORK}", w).replace("{TC}", tc)})
    print(json.dumps(jobs, indent=1))

def grade_commit(w, sha, files, pure, f):
    t = os.path.join(w + ".grade"); shutil.rmtree(t, ignore_errors=True); os.makedirs(t)
    subprocess.run(f"git -C {w} archive {sha} | tar x -C {t}", shell=True, check=True)
    pr = os.path.join(t, f[:-5] + ".pr")
    if os.path.exists(pr):
        x = subprocess.run(["python3", os.path.join(os.path.dirname(os.path.dirname(pure)), "tools", "prs.py"), pr, os.path.join(t, f)], capture_output=True, text=True)
        if x.returncode: shutil.rmtree(t); return {"ok": False, "tests": 0, "failed": -1, "err": x.stderr.strip()[:160]}
    r = subprocess.run([pure, "test", f] + files, cwd=t, capture_output=True, text=True, env={**os.environ, "PURE_TEST_ONLY": "h"})
    shutil.rmtree(t); m = re.search(r"(\d+) tests, (\d+) failed", r.stdout + r.stderr)
    return {"ok": bool(m) and m.group(2) == "0" and r.returncode == 0, "tests": int(m.group(1)) if m else 0, "failed": int(m.group(2)) if m else -1,
            "err": "" if m else (r.stderr.strip().splitlines() or [""])[0][:160]}

def grade(a):
    pure = os.path.join(a.root, "tc-" + a.tc, "build", "pure.real"); H = lambda n: [os.path.join(a.hidden, x + ".pure") for x in n]; d, pj = probe(a); f = pj["file"]
    entries = open(os.path.join(a.root, "logs", a.tc + ".log"), errors="replace").read().split("\n=== ")
    out = []
    for w in sorted(d for d in (os.path.join(a.root, "runs", x) for x in os.listdir(os.path.join(a.root, "runs"))) if os.path.basename(d).startswith(a.name + "-") and not d.endswith(".grade")):
        log = sh("git", "log", "--format=%H %s", "main", cwd=w).splitlines(); commits = {}
        for l in log:
            sha, msg = l.split(" ", 1); m = re.match(r"T(\d)\b", msg)
            if m and m.group(1) not in commits: commits[m.group(1)] = sha
        tasks = {}
        for n, hs in pj["tasks"].items():
            tasks["T" + n] = grade_commit(w, commits[n], H(hs), pure, f) if n in commits else {"ok": False, "err": "no commit"}
        final = grade_commit(w, "main", H(pj["final"]), pure, f)
        mine = [e for e in entries if ("cwd=" + w) in e.split("\n", 1)[0]]
        fails = [e for e in mine if " rc=0 " not in e.split("\n", 1)[0]]
        paren = [e for e in fails if PAREN.search(e)]
        out.append({"run": os.path.basename(w), "tasks_ok": sum(t["ok"] for t in tasks.values()), "final_ok": final["ok"], "final": final, "tasks": tasks,
                    "pure_calls": len(mine), "failed_calls": len(fails), "paren_errors": len(paren), "fix_parens_calls": sum("--fix-parens" in e.split("\n", 1)[0] for e in mine),
                    "paren_heads": [e.split("\n")[1][:150] if "\n" in e else "" for e in paren]})
    print(json.dumps(out, indent=1))

p = argparse.ArgumentParser(); p.add_argument("cmd"); p.add_argument("--name"); p.add_argument("--patch"); p.add_argument("--probe", default="edit"); p.add_argument("--tc"); p.add_argument("--runs", type=int, default=4)
p.add_argument("--hidden"); p.add_argument("--root", default="/tmp/parens-eval"); a = p.parse_args()
a.tc = a.tc or a.name
{"toolchain": toolchain, "prepare": prepare, "grade": grade}[a.cmd](a)
