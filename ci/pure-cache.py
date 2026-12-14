#!/usr/bin/env python3
"""Keep a CI runner's Pure result cache warm from a shared store (docs/ci-cache.md).

The results under $PURE_CACHE are three append-only logs of content-addressed records:
  tests   key 16, result 8, secs 8, closure size 4, bitset bytes 4 (nb), bitset nb   (src/tests.c)
  proofs  key 16, verdict 4, model length 4 (cl), model cl                           (src/smt.c)
  unsat   key 16                                                                     (src/solver.c)
Each key hashes the code a record is about and the compiler (PURE_BUILD_ID), so a record never goes stale: once
the code or the compiler changes, its key is simply never looked up again.  Merging two caches is therefore the
union of their records, and dropping a record only costs recomputing it.  `used` (written by pure when
$PURE_CACHE_MARK is set) lists the keys a run read or wrote: tag T/P/U, then the key.

  pure-cache.py restore --store URL [--dir D] [--trim-mb N]   fetch, merge into D, trim, start marking
  pure-cache.py save    --store URL [--dir D] [--trusted|--untrusted]
  pure-cache.py prepare [--dir D] [--trim-mb N]               trim to the last run's marks if a log is over N MB
  pure-cache.py merge   --dir D SRC...                        union SRC's records into D
  pure-cache.py stat    [--dir D]

Stores: a directory or file:///dir, s3://bucket/prefix (aws CLI), gs://bucket/prefix (gcloud CLI),
http(s)://host/path (GET/PUT, header from $PURE_CACHE_HTTP_HEADER), cmd: ($PURE_CACHE_GET_CMD and
$PURE_CACHE_PUT_CMD, with {file} replaced by a local path).  Only a trusted run saves (see trusted()).
Standard library only."""
import io, os, shutil, struct, subprocess, sys, tarfile, tempfile, urllib.error, urllib.request

LOGS = ("tests", "proofs", "unsat")
TAG = {"tests": b"T", "proofs": b"P", "unsat": b"U"}
OBJECT = "pure-results.tgz"
# pure starts a log over past these sizes (src/tests.c, src/smt.c, src/solver.c); trimming first keeps what is in use
CAP_MB = {"tests": 256, "proofs": 64, "unsat": 64}


def records(name, b):
    """(key, record bytes) in file order; a torn tail is dropped, as pure drops it."""
    at, n = 0, len(b)
    while True:
        if name == "tests":
            if at + 40 > n: return
            (nb,) = struct.unpack_from("<I", b, at + 36); size = 40 + nb
        elif name == "proofs":
            if at + 24 > n: return
            (cl,) = struct.unpack_from("<I", b, at + 20)
            if cl > 4095: return
            size = 24 + cl
        else:
            size = 16
        if at + size > n: return
        yield b[at:at + 16], b[at:at + size]
        at += size


def dedupe(name, chunks):
    """Records of the chunks in order, one per key: the last, which is the one pure would read."""
    last = {}
    for c in chunks:
        for k, r in records(name, c): last.pop(k, None); last[k] = r
    return b"".join(last.values())


def read(path):
    try:
        with open(path, "rb") as f: return f.read()
    except FileNotFoundError:
        return b""


def write(path, data):
    tmp = path + ".tmp"
    with open(tmp, "wb") as f: f.write(data)
    os.replace(tmp, path)


def merge(dst, srcs, marks_of=None):
    """Union of the records; the marks are those of marks_of (default all), so a saved cache carries only the
    marks of the run that saved it, and the next run trims to that run rather than to every run so far."""
    os.makedirs(dst, exist_ok=True)
    for name in LOGS:
        chunks = [read(os.path.join(s, name)) for s in srcs] + [read(os.path.join(dst, name))]  # dst's records win
        if any(chunks): write(os.path.join(dst, name), dedupe(name, chunks))
    marks = b"".join(read(os.path.join(s, "used")) for s in (srcs + [dst] if marks_of is None else marks_of))
    if marks: write(os.path.join(dst, "used"), marks)


def marked(d):
    m = read(os.path.join(d, "used")); out = {t: set() for t in TAG.values()}
    for i in range(0, len(m) - 16, 17): out.setdefault(m[i:i + 1], set()).add(m[i + 1:i + 17])
    return out


def prepare(d, trim_mb):
    """Trim each log over trim_mb to the records the last saved run marked, then clear the marks for this run."""
    os.makedirs(d, exist_ok=True); used = marked(d); have = any(used.values())
    for name in LOGS:
        p = os.path.join(d, name); b = read(p)
        if have and len(b) > min(trim_mb, CAP_MB[name] // 2) << 20:
            keep = used[TAG[name]]
            data = b"".join(r for k, r in records(name, dedupe(name, [b])) if k in keep)
            print(f"pure-cache: {name}: {len(b) >> 10} KB over {trim_mb} MB, kept the last run's {len(data) >> 10} KB")
            write(p, data)
    try: os.remove(os.path.join(d, "used"))
    except FileNotFoundError: pass


def stat(d):
    for name in LOGS:
        b = read(os.path.join(d, name)); n = sum(1 for _ in records(name, b)); u = len({k for k, _ in records(name, b)})
        print(f"{name:7} {len(b):>12} bytes {n:>9} records {u:>9} keys")
    print(f"used    {sum(len(s) for s in marked(d).values()):>9} keys marked")


# ---------------------------------------------------------------- stores: get(url, path) -> bool, put(url, path)
def run(cmd):
    return subprocess.run(cmd, shell=isinstance(cmd, str), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE).returncode == 0


def get(url, path):
    if url.startswith(("s3://", "gs://")):
        tool = ["aws", "s3", "cp", "--only-show-errors"] if url[0] == "s" else ["gcloud", "storage", "cp"]
        return run(tool + [url.rstrip("/") + "/" + OBJECT, path])
    if url.startswith(("http://", "https://")):
        req = urllib.request.Request(url.rstrip("/") + "/" + OBJECT, headers=header())
        try:
            with urllib.request.urlopen(req, timeout=120) as r, open(path, "wb") as f: shutil.copyfileobj(r, f)
            return True
        except urllib.error.HTTPError as e:
            if e.code != 404: print(f"pure-cache: GET {e.code}; starting cold")
            return False
        except OSError as e:
            print(f"pure-cache: GET failed ({e}); starting cold"); return False
    if url.startswith("cmd:"):
        return run(os.environ["PURE_CACHE_GET_CMD"].replace("{file}", path)) and os.path.getsize(path) > 0
    src = os.path.join(url[7:] if url.startswith("file://") else url, OBJECT)
    if not os.path.exists(src): return False
    shutil.copyfile(src, path); return True


def put(url, path):
    if url.startswith(("s3://", "gs://")):
        tool = ["aws", "s3", "cp", "--only-show-errors"] if url[0] == "s" else ["gcloud", "storage", "cp"]
        return run(tool + [path, url.rstrip("/") + "/" + OBJECT])
    if url.startswith(("http://", "https://")):
        with open(path, "rb") as f: body = f.read()
        req = urllib.request.Request(url.rstrip("/") + "/" + OBJECT, data=body, method="PUT",
                                     headers={**header(), "Content-Type": "application/gzip"})
        try:
            with urllib.request.urlopen(req, timeout=300): return True
        except OSError as e:
            print(f"pure-cache: PUT failed ({e})"); return False
    if url.startswith("cmd:"):
        return run(os.environ["PURE_CACHE_PUT_CMD"].replace("{file}", path))
    d = url[7:] if url.startswith("file://") else url; os.makedirs(d, exist_ok=True)
    tmp = os.path.join(d, OBJECT + f".{os.getpid()}"); shutil.copyfile(path, tmp); os.replace(tmp, os.path.join(d, OBJECT))
    return True


def header():
    h = os.environ.get("PURE_CACHE_HTTP_HEADER", "")
    return dict([[x.strip() for x in h.split(":", 1)]]) if ":" in h else {}


def fetch(url, tmp):
    """The store's results unpacked into tmp/remote, or None."""
    obj = os.path.join(tmp, OBJECT)
    if not get(url, obj): return None
    out = os.path.join(tmp, "remote"); os.makedirs(out)
    try:
        with tarfile.open(obj, "r:gz") as t:
            for m in t.getmembers():  # only the known plain files: a hostile archive cannot write elsewhere
                if m.isfile() and m.name in LOGS + ("used",):
                    with open(os.path.join(out, m.name), "wb") as f: shutil.copyfileobj(t.extractfile(m), f)
    except (tarfile.TarError, OSError, EOFError) as e:
        print(f"pure-cache: the stored results are unreadable ({e}); starting cold"); return None
    return out


def trusted():
    """Whether this run's results may be shared.  A result recorded by a run is only as good as the code that ran:
    a pull request can change the compiler or the build and record "proved" for anything, so only runs of code
    already on a protected branch save.  Untrusted runs still restore and use the store."""
    e = os.environ.get
    if e("PURE_CACHE_TRUSTED") in ("0", "1"): return e("PURE_CACHE_TRUSTED") == "1"
    if e("GITHUB_ACTIONS") == "true":
        return e("GITHUB_EVENT_NAME") in ("push", "schedule", "workflow_dispatch", "merge_group") and e("GITHUB_REF") == "refs/heads/" + default_branch()
    if e("GITLAB_CI"):
        return e("CI_COMMIT_REF_PROTECTED") == "true" and not e("CI_MERGE_REQUEST_IID")
    if e("BUILDKITE"):
        return e("BUILDKITE_PULL_REQUEST") == "false" and e("BUILDKITE_BRANCH") == e("BUILDKITE_PIPELINE_DEFAULT_BRANCH")
    if e("CIRCLECI"):
        return not e("CIRCLE_PR_NUMBER") and not e("CIRCLE_PULL_REQUEST") and e("CIRCLE_BRANCH") in ("main", "master")
    return False


def default_branch():
    return os.environ.get("PURE_CACHE_BRANCH") or os.environ.get("DEFAULT_BRANCH") or "main"


def tar(d, path):
    with tarfile.open(path, "w:gz", compresslevel=6) as t:
        for name in LOGS + ("used",):
            p = os.path.join(d, name)
            if os.path.exists(p):
                info = t.gettarinfo(p, name); info.mtime = 0; info.uid = info.gid = 0; info.uname = info.gname = ""
                with open(p, "rb") as f: t.addfile(info, f)


def main(argv):
    if not argv: print(__doc__); return 2
    cmd, args = argv[0], argv[1:]
    opt = {"--dir": os.environ.get("PURE_CACHE", ".pure-cache"), "--store": os.environ.get("PURE_CACHE_STORE"),
           "--trim-mb": "32"}; flags = []; rest = []
    i = 0
    while i < len(args):
        if args[i] in opt: opt[args[i]] = args[i + 1]; i += 2
        else: (flags if args[i].startswith("--") else rest).append(args[i]); i += 1
    d, store, trim = opt["--dir"], opt["--store"], int(opt["--trim-mb"])
    if cmd == "stat": stat(d); return 0
    if cmd == "prepare": prepare(d, trim); return 0
    if cmd == "merge": merge(d, rest); return 0
    if cmd in ("restore", "save") and not store: print("pure-cache: no store (--store URL or $PURE_CACHE_STORE)"); return 2
    with tempfile.TemporaryDirectory() as tmp:
        if cmd == "restore":
            r = fetch(store, tmp)
            if r: merge(d, [r]); print(f"pure-cache: restored from {store}")
            else: print(f"pure-cache: nothing stored at {store} yet")
            prepare(d, trim); return 0
        if cmd == "save":
            ok = "--trusted" in flags or ("--untrusted" not in flags and trusted())
            if not ok: print("pure-cache: an untrusted run (a pull request or an unprotected branch): not saving"); return 0
            r = fetch(store, tmp)  # union with what others saved since this run restored
            out = os.path.join(tmp, "out"); os.makedirs(out)
            merge(out, ([r] if r else []) + [d], marks_of=[d])
            obj = os.path.join(tmp, "upload.tgz"); tar(out, obj)
            if put(store, obj): print(f"pure-cache: saved {os.path.getsize(obj) >> 10} KB to {store}"); return 0
            return 1
    print(__doc__); return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
