#!/usr/bin/env python3
"""A new agent container starts warm: the compiler, AWS-LC and every test and proof result main's CI recorded.

    python3 tools/warm.py restore      # in a fresh checkout (the SessionStart hook in .claude/settings.json runs it)
    python3 tools/warm.py pack DIR     # CI's warm job: what restore unpacks

CI's `warm` job (.github/workflows/ci.yml, pushes to main only) runs every example's tests and claims and uploads the
artifact pure-warm-BUILD_ID (`make build-id`: a checksum of src/ and the AWS-LC pin, the id the compiler embeds).
restore takes the newest such artifact of main:
  - one built from these compiler sources: build/pure, its runtimes and AWS-LC, touched newer than their sources so
    make finds nothing to do, and tools/verify.py's record (keyed by the binary's hash), so verify reruns only what
    differs from main;
  - otherwise the newest one: AWS-LC (make then builds only the compiler, about 10 s) and the results, which stay
    valid for every definition whose Merkle hash and compiler are unchanged.
The result logs are content-addressed and append-only, so they are appended to any already here (a union).  Without
gh, network or an artifact it does nothing.  Cold, a fresh container spends ~50 s on make and ~5 min proving
crux-app-pure alone; warm, restore takes a few seconds (docs/ci-cache.md).
"""
import json, os, shutil, subprocess, sys, tempfile, time, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BINS = ["build/pure", "build/pure-rt", "build/pure-rt-lite"]
LOGS = ["tests", "proofs", "unsat"]


def sh(*cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, **kw)


def build_id():
    return sh("make", "-s", "build-id").stdout.strip()


def pack(out):
    cache = os.environ.get("PURE_CACHE") or os.path.join(ROOT, ".pure-cache")
    state = os.environ.get("PURE_VERIFY_STATE") or os.path.join(ROOT, "build/verify/state.json")
    os.makedirs(os.path.join(out, "cache"), exist_ok=True)
    for b in BINS:
        os.makedirs(os.path.dirname(os.path.join(out, b)), exist_ok=True)
        shutil.copy2(os.path.join(ROOT, b), os.path.join(out, b))
    shutil.copytree(os.path.join(ROOT, "build/aws-lc/host"), os.path.join(out, "build/aws-lc/host"), dirs_exist_ok=True)
    for l in LOGS:
        if os.path.exists(os.path.join(cache, l)):
            shutil.copy2(os.path.join(cache, l), os.path.join(out, "cache", l))
    if os.path.exists(state):
        shutil.copy2(state, os.path.join(out, "verify.json"))
    json.dump({"build_id": build_id(), "sha": os.environ.get("GITHUB_SHA", "")}, open(os.path.join(out, "manifest.json"), "w"))
    print(build_id())


def repo():
    url = sh("git", "remote", "get-url", "origin").stdout.strip()
    for p in ("github.com/", "github.com:"):
        if p in url:
            return url.split(p, 1)[1].removesuffix(".git").strip("/")
    return "d12/pure"


def artifacts(r, name=None):
    q = f"repos/{r}/actions/artifacts?per_page=100" + (f"&name={name}" if name else "")
    p = sh("gh", "api", q, timeout=30)
    if p.returncode:
        return []
    arts = json.loads(p.stdout).get("artifacts", [])
    # main's pushes only: a pull request's run never uploads one, and results from any other ref are not trusted
    return sorted((a for a in arts if a["name"].startswith("pure-warm-") and not a.get("expired")
                   and (a.get("workflow_run") or {}).get("head_branch") == "main"), key=lambda a: a["created_at"], reverse=True)


def restore():
    t0 = time.time()
    if shutil.which("gh") is None:
        return print("warm: no gh, nothing restored", file=sys.stderr)
    bid, r = build_id(), repo()
    exact = artifacts(r, f"pure-warm-{bid}")
    arts = exact or artifacts(r)
    if not arts:
        return print("warm: no artifact from main's CI yet", file=sys.stderr)
    a, same = arts[0], bool(exact)
    tmp = tempfile.mkdtemp(prefix="pure-warm-")
    try:
        z = os.path.join(tmp, "a.zip")
        with open(z, "wb") as f:
            if subprocess.run(["gh", "api", f"repos/{r}/actions/artifacts/{a['id']}/zip"], stdout=f, timeout=120).returncode:
                return print("warm: download failed", file=sys.stderr)
        x = os.path.join(tmp, "x")
        with zipfile.ZipFile(z) as zf:
            for m in zf.namelist():  # our own CI's artifact, still checked: nothing lands outside the directory
                if m.startswith("/") or ".." in m.split("/"):
                    return print("warm: unexpected path in the artifact", file=sys.stderr)
            zf.extractall(x)
        lib = os.path.join(ROOT, "build/aws-lc/host")
        if not os.path.exists(os.path.join(lib, "libcrypto.a")):
            shutil.copytree(os.path.join(x, "build/aws-lc/host"), lib, dirs_exist_ok=True)
        for f in ("libcrypto.a", "libssl.a"):
            os.utime(os.path.join(lib, f))
        took = []
        if same and not os.path.exists(os.path.join(ROOT, "build/pure")):
            for b in BINS:
                shutil.copy2(os.path.join(x, b), os.path.join(ROOT, b))
                os.chmod(os.path.join(ROOT, b), 0o755)
                os.utime(os.path.join(ROOT, b))
            took.append("compiler")
            st = os.path.join(ROOT, "build/verify/state.json")
            if os.path.exists(os.path.join(x, "verify.json")) and not os.path.exists(st):
                os.makedirs(os.path.dirname(st), exist_ok=True)
                shutil.copy2(os.path.join(x, "verify.json"), st)
        cache = os.environ.get("PURE_CACHE") or os.path.join(ROOT, ".pure-cache")
        os.makedirs(cache, exist_ok=True)
        for l in LOGS:
            src = os.path.join(x, "cache", l)
            if os.path.exists(src):
                with open(src, "rb") as i, open(os.path.join(cache, l), "ab") as o:
                    shutil.copyfileobj(i, o)
                took.append(l)
        # make builds what is left (the compiler, when main's was built from other sources; deptrace.so)
        m = subprocess.run(["make", "all"], cwd=ROOT, capture_output=True, text=True)
        print(f"warm: {', '.join(took) or 'AWS-LC'} from main's CI ({a['name']}, {a['created_at']}); make "
              f"{'ok' if m.returncode == 0 else 'failed'}; {time.time() - t0:.1f} s", file=sys.stderr)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "pack":
        pack(sys.argv[2])
    elif len(sys.argv) == 2 and sys.argv[1] == "restore":
        restore()
    else:
        sys.exit(__doc__)
