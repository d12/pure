#!/usr/bin/env python3
"""Packs traces recorded by tools/railsrecord.rb into one small file a repository can keep, for tools/replay.py and CI.

  python3 tools/replaypack.py TRACES... -o requests.xz --sql schema.sh --trace-sql RECORD_SQL --same RESULTS.json
      [--alias OLD=NEW]... [--refuse REGEX]... [--email-ok REGEX] [--merge PACK --replaced SPEC_REGEX]

--same is what `replay.py TRACES --json` wrote: the traces it found the same are packed, each with the hash of the port's
answer.  A replay that gives that answer again needs no comparison, so Rails' response bodies, most of the bytes, go in a
second file beside the first (requests.bodies.xz) that is read only when an answer changed.

--merge PACK keeps that pack's traces but those whose spec matches --replaced, the specs TRACES were recorded from again:
a change to a few specs then needs a recording of those alone.  The kept rows are cut to --sql's columns, NULL where a column is new.

One JSON trace a line, compressed together (rows and pages repeat, so 9,600 traces of 180 MB come to a few MB).  Kept: the
port's columns of the tables that hold rows, and after the request only the tables it changed.  --alias replaces a value
that must not leave the recording (an account id), as in replay.py, which then needs no --alias.
Nothing leaves that shouldn't: a trace that matches a --refuse regex (names kept out of the repository) is left out and
counted, and packing stops when an e-mail address at a domain --email-ok doesn't match, or a string shaped like a live
key, is in a trace that stays.
"""
import argparse, collections, json, lzma, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replay

SECRETS = re.compile(r"sk_live_\w+|rk_live_\w+|AKIA[0-9A-Z]{16}|ghp_\w{20,}|github_pat_\w+|xox[bp]-[\w-]+|AIza[\w-]{35}|-----BEGIN[A-Z ]*PRIVATE KEY")
EMAIL = re.compile(r"(?<=[\w.+-])@([\w-]+(?:\.[\w-]+)+)")  # from the @: a pattern for the name before it is quadratic on long tokens


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("traces", nargs="+")
    ap.add_argument("-o", required=True)
    ap.add_argument("--sql", required=True)
    ap.add_argument("--trace-sql", required=True)
    ap.add_argument("--alias", action="append", default=[])
    ap.add_argument("--refuse", action="append", default=[], help="leave out traces matching this (case ignored)")
    ap.add_argument("--email-ok", default=r"(^|\.)(example\.(com|org|net)|test)$")
    ap.add_argument("--same", required=True, help="replay.py --json output for these traces")
    ap.add_argument("--merge", metavar="PACK", help="a pack whose other traces stay (it may be -o itself)")
    ap.add_argument("--replaced", metavar="SPEC_REGEX", help="with --merge: the specs recorded again, whose old traces go")
    a = ap.parse_args()
    if bool(a.merge) != bool(a.replaced):
        ap.error("--merge and --replaced go together")
    cols, a.trace_cols = replay.columns(a.sql), replay.columns(a.trace_sql)
    same = {r["trace"]: r["out"] for r in json.load(open(a.same))["results"] if r.get("kind") == "same"}
    refuse = re.compile("|".join(a.refuse), re.I) if a.refuse else None
    out, left, bad = [], collections.Counter(), collections.Counter()
    for name, text in replay.sources(a):
        if '"request":' not in text:
            continue
        if name not in same:
            left["not the same"] += 1
            continue
        tr = json.loads(replay.trace_text(text, a))
        t, post = {k: v for k, v in tr.items() if k not in ("pre", "post", "effects")}, tr["post"]
        t["wrote"] = sorted(x for x in tr["pre"] if x not in cols and tr["pre"][x] != post.get(x, ""))
        cut = lambda x, v: replay.project(v, a.trace_cols.get(x), cols[x])
        t["pre"] = {x: cut(x, v) for x, v in tr["pre"].items() if v and x in cols}
        t["post"] = {x: cut(x, v) for x, v in post.items() if x in cols and v != tr["pre"].get(x, "")}
        line = json.dumps(t, ensure_ascii=False, separators=(",", ":"))
        if refuse and refuse.search(line):
            left["refused"] += 1
            continue
        bad.update("e-mail at " + d for d in EMAIL.findall(line) if not re.search(a.email_ok, d, re.I))
        bad.update("key " + k[:12] + "..." for k in SECRETS.findall(line))
        t["response"], body = dict(t["response"], body=None), t["response"]["body"]
        t["out"] = same[name]
        out.append((tr.get("spec") or "", name, json.dumps(t, ensure_ascii=False, separators=(",", ":")), json.dumps(body, ensure_ascii=False)))
    if a.merge:
        gone, was = re.compile(a.replaced), collections.Counter()
        with lzma.open(a.merge, "rt", encoding="utf-8") as f, lzma.open(replay.bodies(a.merge), "rt", encoding="utf-8") as g:
            had = json.loads(next(f))["cols"]
            for i, (line, body) in enumerate(zip(f, g, strict=True), 2):
                t = json.loads(line)
                hit = bool(gone.search(t.get("spec") or ""))
                was["replaced" if hit else "kept"] += 1
                if hit:
                    continue
                if had != cols:
                    for k in ("pre", "post"):
                        t[k] = {x: replay.project(v, had[x], cols[x]) for x, v in t[k].items() if x in cols}
                    line = json.dumps(t, ensure_ascii=False, separators=(",", ":"))
                out.append((t.get("spec") or "", f"{i:08}", line.rstrip("\n"), body.rstrip("\n")))
        print(f"{a.merge}: {dict(was)}")
    if bad:
        sys.exit("replaypack: not written; these need an --alias, a --refuse or --email-ok:\n" + "\n".join(f"{n:6} {k}" for k, n in bad.most_common(60)))
    out.sort()
    for path, head, k in ((a.o, json.dumps({"cols": cols}, separators=(",", ":")) + "\n", 2), (replay.bodies(a.o), "", 3)):
        with lzma.open(path, "wt", encoding="utf-8", preset=9 | lzma.PRESET_EXTREME) as f:
            f.write(head)
            f.writelines(x[k] + "\n" for x in out)
    size = lambda k, p: f"{sum(len(x[k]) for x in out) >> 20} MB as {os.path.getsize(p) / 1e6:.2f} MB"
    print(f"{len(out)} traces, {size(2, a.o)}; bodies {size(3, replay.bodies(a.o))}; left out: {dict(left)}")


if __name__ == "__main__":
    main()
