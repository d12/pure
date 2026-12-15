#!/usr/bin/env python3
"""Front-end bundle size guard (docs/frontend-wasm.md, "Bundle size"): the gzipped bytes a browser downloads for every
front end in the repository, compared exactly with bench/bundle-baseline.json.

    python3 tools/bundle.py               # build every bundle, compare, exit 1 if any grew (or a new one has no baseline)
    python3 tools/bundle.py --update      # write the baseline (commit it; the PR says what grew and why)
    python3 tools/bundle.py --only draw   # bundles whose name starts with a prefix (repeatable)
    python3 tools/bundle.py --why NAME    # one bundle's code bytes by name prefix and its largest functions (pure wasm --sizes)

Every number is exact and needs no tolerance: `pure wasm --gzip` compresses with Pure's own deflate (src/deflate.c),
the module is a function of the source, and the shim's minified files are gzipped here at level 9 with no timestamp.
So any growth is real code reaching the browser, and the guard refuses all of it until the baseline says so: that is
what makes bundle cost a decision in review instead of a drift.  Shrinking passes, and prints a hint to --update.

A module holds only what its step entry reaches (src/wasm.c, w_reach), so a bundle grows when the front end itself,
or a shared function it calls, starts reaching more.  `--why` shows where the bytes go.
"""
import argparse, gzip, io, json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, "build/pure")
BASE = os.path.join(ROOT, "bench/bundle-baseline.json")

# (name, files, step entry): files load their own ; load: lines.  Each is a module a page downloads.
MODULES = [
    ("todo", ["lib/bytes.pure", "lib/json.pure", "framework/http.pure", "framework/html.pure", "framework/ui.pure",
              "framework/view.pure", "framework/assets.pure", "examples/ui.pure"], "todo.main"),
    ("signup", ["examples/signup.pure"], "su.main"),
    ("screens", ["examples/screens.pure"], "sc.main"),
    ("photo", ["examples/photo.pure"], "ph.main"),
    ("keys", ["examples/keys.pure"], "kb.main"),
    ("room", ["examples/room.pure"], "rm.main"),
    ("biglist", ["examples/biglist.pure"], "bl.main"),
    ("jot", ["examples/jot.pure"], "jot.main"),
    ("toasts", ["examples/toasts.pure"], "tn.main"),
    ("order", ["examples/order.pure"], "od.main"),
    ("find", ["examples/find.pure"], "fd.main"),
    ("when", ["examples/when.pure"], "wn.main"),
    ("draw", ["apps/excalidraw/app.pure"], "xa.main"),
]
# the shim as served (tools/jsmin.py output); ui-dev only in development, so it is listed but not in a page's total
SHIM = ["ui", "ui-x", "ui-y", "ui-net", "ui-dev"]


def gz(b):
    o = io.BytesIO()
    with gzip.GzipFile(fileobj=o, mode="wb", compresslevel=9, mtime=0) as g:
        g.write(b)
    return len(o.getvalue())


def extra_modules():  # bundles other files declare: a line "; bundle: NAME ENTRY" in a front end's source
    out = []
    for d in ("examples", "examples/app", "apps"):
        for dp, _, fs in os.walk(os.path.join(ROOT, d)):
            for f in sorted(fs):
                if not f.endswith(".pure"):
                    continue
                p = os.path.join(dp, f)
                with open(p, encoding="utf-8", errors="replace") as h:
                    for line in h.read(4000).split("\n")[:5]:
                        m = re.match(r"; bundle: (\S+) (\S+)$", line)
                        if m:
                            out.append((m.group(1), [os.path.relpath(p, ROOT)], m.group(2)))
    return out


def measure(only, why=None):
    res = {}
    mods = MODULES + [m for m in extra_modules() if m[0] not in {n for n, _, _ in MODULES}]
    with tempfile.TemporaryDirectory() as tmp:
        for name, files, entry in mods:
            if only and not any(name.startswith(o) for o in only):
                continue
            out = os.path.join(tmp, name + ".wasm")
            args = [PURE, "wasm", *files, "-o", out, "--step", entry, "--gzip"] + (["--sizes"] if why == name else [])
            r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
            if r.returncode:
                sys.exit(f"bundle {name}: {' '.join(args[1:])} failed:\n{r.stdout}{r.stderr}")
            if why == name:
                print(r.stdout + r.stderr)
            res["wasm." + name] = os.path.getsize(out + ".gz")
        for s in SHIM:
            if only and not any(("js." + s).startswith(o) or s.startswith(o) for o in only):
                continue
            with open(os.path.join(ROOT, "framework", s + ".min.js"), "rb") as h:
                res["js." + s] = gz(h.read())
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--update", action="store_true")
    ap.add_argument("--only", action="append", default=[])
    ap.add_argument("--why")
    a = ap.parse_args()
    if not os.path.exists(PURE):
        subprocess.run(["make", "-s"], cwd=ROOT, check=True)
    if a.why:
        measure([a.why], a.why)
        return
    got = measure(a.only)
    base = json.load(open(BASE)) if os.path.exists(BASE) else {}
    if a.update:
        new = dict(base) if a.only else {}
        new.update(got)
        with open(BASE, "w") as h:
            json.dump(dict(sorted(new.items())), h, indent=1)
            h.write("\n")
        print(f"bundle: wrote {len(got)} sizes to {os.path.relpath(BASE, ROOT)}")
    bad, shrunk = [], []
    for k, v in sorted(got.items()):
        b = base.get(k)
        mark = "" if b is None or b == v else f" ({v - b:+d})"
        print(f"{k:<16} {v:>7} B gz{mark}")
        if a.update:
            continue
        if b is None:
            bad.append(f"{k}: no baseline (run tools/bundle.py --update and commit bench/bundle-baseline.json)")
        elif v > b:
            bad.append(f"{k}: {b} -> {v} B gzipped (+{v - b}); if the growth is wanted, run tools/bundle.py --update and say why in the PR")
        elif v < b:
            shrunk.append(k)
    if shrunk:
        print(f"bundle: {len(shrunk)} smaller than the baseline ({', '.join(shrunk)}): tools/bundle.py --update records it")
    if bad:
        print("bundle: grew:\n  " + "\n  ".join(bad))
        sys.exit(1)


if __name__ == "__main__":
    main()
