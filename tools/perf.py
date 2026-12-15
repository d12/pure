#!/usr/bin/env python3
"""Performance regression guard (docs/perf.md): every metric is a count that does not depend on how busy the machine is,
compared with the baseline committed in bench/perf-baseline.json.

    python3 tools/perf.py                 # measure everything, compare, exit 1 on a regression (or a stale baseline)
    python3 tools/perf.py --only req-     # metrics whose name starts with a prefix (repeatable)
    python3 tools/perf.py --update        # measure and write this machine's baseline (commit it, saying why it moved)
    python3 tools/perf.py --update-from-ci   # CI runner's baseline from what its perf job measured for HEAD
    python3 tools/perf.py --needed        # CI: print needed=true|false: false when every input is as it was at the last pass

Times are counted in instructions retired, under valgrind (cachegrind, no cache simulation): the same binary on the
same input retires the same instructions on a loaded laptop and an idle server (runs agree to 1e-7), so a 3% band
needs no repeats and never flakes.  Instructions are not time (a cache miss is one instruction), so this catches
codegen, algorithmic and caching regressions, not memory-layout ones; bench/run.sh and bench/bytes.sh still time.

Metrics (Ir = instructions; each line of the baseline is one):
  run.K, bytes.K, req.K   Ir of n calls of a kernel: bench/kernels.pure (C-like loops), bench/bytes.pure (JSON, HTML,
                          HTTP parse and render) and bench/perf.pure (whole requests through the feed app's handle,
                          rendered as pure serve sends them), less the same file's run at n = 0
  load.F                  Ir to load, check and compile file F and run its entry at n = 0 (compile time)
  code.F                  bytes of machine code compiled for F (the production build, with inlining)
  edit.load, edit.each    gen_scale's 10k definitions and 600 tests: load + run every test; then Ir per edit (pure session)
  edit.reran              tests rerun over those 50 edits (exact: selection must not widen)
  prove.K                 Ir of proving claim K with the own solver; its verdict must stay "proved"
  warm.test               Ir of `pure test` on the feed app when nothing changed (every result reused)
  warm.reuse, warm.verify exact: tests reused on a warm `pure test`; files tools/verify.py reruns when nothing changed
  size.F                  bytes of a binary (the runtime linked into programs `pure build` writes)
"""
import argparse, concurrent.futures as cf, glob, hashlib, io, json, os, platform, re, shutil, subprocess, sys, tempfile, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, "build/pure")
BASE = os.path.join(ROOT, "bench/perf-baseline.json")
# glibc and AWS-LC pick memcpy, strlen and crypto variants by CPUID, and a runner may be Intel or AMD: pin both to the
# plain x86-64 versions so the count depends on the binaries and glibc's version, not on the CPU
PIN = {"OPENSSL_ia32cap": "0:0", "GLIBC_TUNABLES": "glibc.cpu.hwcaps=" + ",".join("-" + c for c in (
    "AVX2 ERMS FSRM AVX AVX512F AVX512VL AVX512BW AVX512DQ BMI1 BMI2 LZCNT MOVBE POPCNT RTM SSE4_2 SSSE3 SSE4_1 FMA XSAVEC".split())) +
    ":glibc.cpu.x86_non_temporal_threshold=0x400000:glibc.cpu.x86_rep_movsb_threshold=0x2000:glibc.cpu.x86_rep_stosb_threshold=0x800"
    ":glibc.cpu.x86_data_cache_size=0x8000:glibc.cpu.x86_shared_cache_size=0x100000"}
TOL = 0.03
# the counts in load, compile and prove go through glibc (malloc, qsort, ld.so), so each glibc keeps its own baseline:
# the sandbox's Ubuntu 24.04 and CI's runner differ by up to 6% there (generated code agrees to 0.1%)
GLIBC = f"{platform.machine()} {' '.join(os.confstr('CS_GNU_LIBC_VERSION').split()) if hasattr(os, 'confstr') else platform.system()}"


def compiler():
    """the compiler that built the binaries being measured: its code moves load, compile and prove counts by up to 8%
    (gcc 13 vs 15 on the same commit), so it is part of the section's name"""
    try:
        with open(os.path.join(ROOT, "build/pure-rt-lite"), "rb") as f:
            m = re.search(rb"GCC: \([^)]*\) ([\d.]+)|clang version ([\d.]+)", f.read())
    except OSError:
        return "unbuilt"
    return ("gcc " + m[1].decode()) if m and m[1] else ("clang " + m[2].decode()) if m else "cc ?"


HOST = None  # GLIBC + compiler, set in main() once the binaries exist; Ir and sizes; exact counts use 0
VG = ["valgrind", "--tool=cachegrind", "--cache-sim=no", "--smc-check=all-non-file", "--trace-children=yes",
      "--cachegrind-out-file=/dev/null"]

# (prefix, file, [(kernel, n)]): n sized so each kernel is 10-200 M instructions, about a second under valgrind
RUNS = [
    ("run", "bench/kernels.pure", [("nested", 1000), ("primes", 100000), ("chain", 1000000), ("collatz", 30000), ("strings", 1000000)]),
    ("bytes", "bench/bytes.pure", [("quote-plain", 2000), ("quote-esc", 1000), ("html-esc", 1000), ("join20", 200), ("cat3", 2000),
                                   ("slice", 5000), ("fmt", 5000), ("eq", 5000), ("find", 2000), ("parse", 1000), ("render", 2000)]),
    ("req", "bench/perf.pure", [("req-feed", 50), ("req-page", 50), ("req-post", 50), ("req-json", 50)]),
]
PROOFS = [("examples/app/feed.pure", "app-home-status"), ("examples/app/feed.pure", "app-session-roundtrip")]
EXACT = ("edit.reran", "warm.reuse", "warm.verify")


def loads(f):
    with open(os.path.join(ROOT, f)) as h:
        m = re.match(r"; load: (.*)", h.readline())
    return (m.group(1).split() if m else []) + [f]


def ir(cmd, env=None):
    """instructions retired by cmd and every process it forks, and its output"""
    e = {**os.environ, "PURE_CACHE": "off", **PIN, **(env or {})}
    p = subprocess.run(VG + cmd, cwd=ROOT, env=e, capture_output=True, text=True)
    n = [int(x.replace(",", "")) for x in re.findall(r"I\s+refs:\s+([\d,]+)", p.stderr)]
    if p.returncode or not n:
        raise RuntimeError(f"{' '.join(cmd)} failed ({p.returncode}):\n{p.stderr[-2000:]}")
    return sum(n), p.stdout + p.stderr


def jobs():
    """name -> thunk returning {metric: value}"""
    out = {}
    for pre, f, ks in RUNS:
        stem = os.path.basename(f)[:-5]
        def file_job(pre=pre, f=f, ks=ks, stem=stem):
            base, err = ir([PURE, "run"] + loads(f) + [ks[0][0], "0"])
            r = {f"load.{stem}": base}
            m = re.search(r"\((\d+) bytes\)", err)
            if m:
                r[f"code.{stem}"] = int(m.group(1))
            return r, base
        out[f"load.{stem}"] = file_job
        for k, n in ks:
            m = f"{pre}.{k.removeprefix(pre + '-')}"
            out[m] = (lambda m=m, f=f, k=k, n=n: {m: ir([PURE, "run"] + loads(f) + [k, str(n)])[0]}, f"load.{stem}")
    for f, c in PROOFS:
        def proof(f=f, c=c):
            n, err = ir([PURE, "prove"] + loads(f), {"PURE_SOLVER": "own", "PURE_PROVE_ONLY": c})
            if not re.search(rf"^{re.escape(c)}\s+proved", err, re.M):
                raise RuntimeError(f"claim {c} is no longer proved:\n{err[-1500:]}")
            return {f"prove.{c}": n}
        out[f"prove.{c}"] = proof
    out["edit"] = edit
    out["warm"] = warm
    out["size"] = lambda: {f"size.{b}": os.path.getsize(os.path.join(ROOT, "build", b)) for b in ("pure-rt-lite", "pure-rt")}
    return out


def edit():
    t = tempfile.mkdtemp()
    try:
        subprocess.run([sys.executable, "bench/gen_scale.py", f"{t}/s.pure", f"{t}/s.edits", "10000", "600", "50"], cwd=ROOT, check=True, capture_output=True)
        a, _ = ir([PURE, "session", f"{t}/s.pure", "/dev/null", "--no-prove", "--no-check"])
        b, err = ir([PURE, "session", f"{t}/s.pure", f"{t}/s.edits", "--no-prove", "--no-check"])
        m = re.search(r"reran (\d+) tests", err)
        return {"edit.load": a, "edit.each": (b - a) // 50, "edit.reran": int(m.group(1))}
    finally:
        shutil.rmtree(t, ignore_errors=True)


def warm():
    t = tempfile.mkdtemp()
    try:
        f = loads("examples/app/feed.pure")
        env = dict(os.environ, PURE_CACHE=f"{t}/c")
        subprocess.run([PURE, "test"] + f, cwd=ROOT, env={**env, **PIN}, capture_output=True, check=True)
        n, err = ir([PURE, "test"] + f, {"PURE_CACHE": f"{t}/c"})
        m = re.search(r"(\d+) results reused", err)
        venv = dict(env, PURE_VERIFY_STATE=f"{t}/v.json")
        v = [json.loads(subprocess.run([sys.executable, "tools/verify.py", "--only", "examples/app/feed.pure", "--no-prove", "--no-browser"],
                                       cwd=ROOT, env=venv, capture_output=True, text=True).stdout) for _ in range(2)]
        return {"warm.test": n, "warm.reuse": int(m.group(1)) if m else 0, "warm.verify": v[1]["tests"]["ran"]}
    finally:
        shutil.rmtree(t, ignore_errors=True)


def measure(only, workers):
    js = jobs()
    sel = lambda name: not only or any(name.startswith(o) or o.startswith(name) for o in only)
    res, bases = {}, {}
    with cf.ThreadPoolExecutor(workers) as ex:
        need_load = {j[1] for n, j in js.items() if isinstance(j, tuple) and sel(n)}
        futs = {n: ex.submit(j) for n, j in js.items() if not isinstance(j, tuple) and (sel(n) or n in need_load)}
        runs = {n: ex.submit(j[0]) for n, j in js.items() if isinstance(j, tuple) and sel(n)}
        for n, fu in futs.items():
            v = fu.result()
            if isinstance(v, tuple):
                v, bases[n] = v
            res.update(v)
        for n, fu in runs.items():
            (k, v), = fu.result().items()
            res[k] = v - bases[js[n][1]]
    return {k: v for k, v in res.items() if sel(k)}


def inputs_key():
    h = hashlib.blake2b(digest_size=16)
    files = ["build/pure", "build/pure-rt", "build/pure-rt-lite", "tools/perf.py", "tools/verify.py", "bench/perf-baseline.json", "bench/gen_scale.py"]
    for pre, f, _ in RUNS:
        files += loads(f)
    for f, _ in PROOFS:
        files += loads(f)
    for f in sorted(set(files)):
        h.update(f.encode())
        with open(os.path.join(ROOT, f), "rb") as x:
            h.update(hashlib.blake2b(x.read()).digest())
    return h.hexdigest()


def write_base(base):
    with open(BASE, "w") as f:
        f.write("{\n" + ",\n".join(f'  "{h}": {{\n' + ",\n".join(f'    "{k}": {m[k]}' for k in sorted(m)) + "\n  }"
                                     for h, m in sorted(base.items())) + "\n}\n")


def from_ci(base):
    """the metrics CI's perf job measured for this commit (artifact perf-measured), into that runner's section"""
    sha = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
    gh = lambda path: subprocess.run(["gh", "api", path], cwd=ROOT, capture_output=True, check=True).stdout
    for run in json.loads(gh(f"repos/{{owner}}/{{repo}}/actions/runs?head_sha={sha}&per_page=20"))["workflow_runs"]:
        for art in json.loads(gh(f"repos/{{owner}}/{{repo}}/actions/runs/{run['id']}/artifacts"))["artifacts"]:
            if art["name"] == "perf-measured":
                with zipfile.ZipFile(io.BytesIO(gh(f"repos/{{owner}}/{{repo}}/actions/artifacts/{art['id']}/zip"))) as z:
                    got = json.loads(z.read("perf.json"))
                base.setdefault(got["host"], {}).update(got["metrics"])
                write_base(base)
                print(f"wrote {len(got['metrics'])} metrics for {got['host']} (CI run {run['id']}) to {os.path.relpath(BASE, ROOT)}")
                return 0
    sys.exit(f"no perf-measured artifact for {sha[:12]} yet: push, wait for CI's perf job, then rerun")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--only", action="append", default=[])
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--update-from-ci", action="store_true")
    ap.add_argument("--out")
    ap.add_argument("--needed", action="store_true")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    a = ap.parse_args()
    stamp = os.path.abspath(os.environ.get("PURE_PERF_STAMP") or os.path.join(ROOT, "build/perf-pass"))  # CI caches it
    if a.needed:
        try:
            same = open(stamp).read().strip() == inputs_key()
        except OSError:
            same = False
        print(f"needed={'false' if same else 'true'}")
        return 0
    allb = json.load(open(BASE)) if os.path.exists(BASE) else {}
    if a.update_from_ci:
        return from_ci(allb)
    if not shutil.which("valgrind"):
        sys.exit("perf.py needs valgrind (apt-get install valgrind)")
    got = measure(a.only, a.jobs)
    global HOST
    HOST = f"{GLIBC} {compiler()}"
    if a.out:
        with open(a.out, "w") as f:
            json.dump({"host": HOST, "metrics": got}, f, indent=1)
    if a.update:
        allb.setdefault(HOST, {}).update(got)
        write_base(allb)
        print(f"wrote {len(got)} metrics for {HOST} to {os.path.relpath(BASE, ROOT)}")
        return 0
    bh = HOST if HOST in allb else next(iter(sorted(allb)), HOST)
    base = allb.get(bh, {})
    if bh != HOST:
        print(f"no baseline for {HOST}: comparing with {bh}'s (load, compile and prove counts differ by a few % between glibcs and compilers)")
    bad = []
    print(f"{'metric':24} {'baseline':>15} {'now':>15} {'change':>8}")
    for k in sorted(got):
        b, v = base.get(k), got[k]
        tol = 0 if k in EXACT else TOL
        ch = (v - b) / b if b else (0 if v == b else float("inf"))
        st = "new" if b is None else "SLOWER" if ch > tol else "FASTER" if ch < -tol else ""
        if k in EXACT and b is not None and v != b:
            st = "CHANGED"
        print(f"{k:24} {b if b is not None else '-':>15} {v:>15} {ch * 100 if b is not None else 0:>+7.2f}% {st}")
        if st and st != "new":
            bad.append((k, st))
    if bad:
        print(f"\n{len(bad)} metric(s) outside ±{TOL * 100:.0f}% of bench/perf-baseline.json: " + ", ".join(f"{k} {s}" for k, s in bad))
        print("A regression: fix it.  An intended change (a feature that costs, or a speedup): `python3 tools/perf.py --update` "
              "(--only for just those) for this machine, then after CI's perf job ran on the push `python3 tools/perf.py "
              "--update-from-ci` for CI's runner; commit bench/perf-baseline.json, saying why in the PR.")
        return 1
    if not a.only:
        os.makedirs(os.path.dirname(stamp), exist_ok=True)
        with open(stamp, "w") as f:
            f.write(inputs_key() + "\n")
    print(f"\n{len(got)} metrics within ±{TOL * 100:.0f}% of the baseline for {bh}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
