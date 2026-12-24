#!/usr/bin/env python3
"""Requests out of a Rails app's production log, for tools/railsshadow.rb (docs/shadow-replay.md).

  python3 -I tools/railslog.py LOG... [--routes REGEX] [--per-action N] > requests.jsonl      (- reads standard input)

Reads Lograge lines whose custom options carry the signed-in user's id, a guest's user agent and the parameters as JSON
(`[REQUEST_ID] method=GET path=/api/x controller=C action=a status=200 ... user=7 params={"page":2}`), plain or inside
CloudWatch's JSON (`aws logs filter-log-events`).  One JSON object per distinct request, in the order first seen: method,
path, params, user, ua, controller, action, the statuses production answered, how many times it was asked and one request
id.  Every request is later run from the same database copy, so a repeat would only give the same answer again.

What the log no longer holds cannot be replayed and is counted, by reason, on standard error, never guessed: a parameter
the app filters ([FILTERED]), a list cut short, a parameter object over the log's limit.  A long string the log cut to its
first characters and its length ("abc...(340 chars)") is filled up to that length.
"""
import argparse, collections, hashlib, json, re, sys

LINE = re.compile(r"(?:\[([0-9A-Za-z-]+)\] )?method=([A-Z]+) path=(\S+) (.*)", re.S)
CUT = re.compile(r"\.\.\.\((\d+) chars\)\Z")
ITEMS = re.compile(r"\A\.\.\.\(\d+ items\)\Z")


class Lost(Exception):
    pass


def restore(v):
    if isinstance(v, dict):
        return {k: restore(x) for k, x in v.items()}
    if isinstance(v, list):
        if v and isinstance(v[-1], str) and ITEMS.match(v[-1]):
            raise Lost("a list cut short")
        return [restore(x) for x in v]
    if isinstance(v, str):
        if "[FILTERED]" in v:
            raise Lost("a filtered parameter")
        m = CUT.search(v)
        if m:
            head = v[:m.start()]
            return head + "~" * (int(m.group(1)) - len(head))
    return v


def field(rest, name):
    m = re.search(rf"(?:^| ){name}=(\S+)", rest)
    return m.group(1) if m else None


def parse(line):
    """the request on this line, None if it holds none; raises Lost when the log kept too little of it"""
    m = LINE.search(line.rstrip("\n"))
    if not m:
        return None
    rid, method, path, rest = m.groups()
    rest, has, params = rest.partition(" params=")
    head, _, ua = rest.partition(" ua=")
    r = {"id": rid, "method": method, "path": path, "controller": field(head, "controller"), "action": field(head, "action"),
         "status": int(field(head, "status") or 0), "user": int(u) if (u := field(head, "user")) else None,
         "ua": ua.partition(" error=")[0], "params": {}}
    if has:
        try:
            r["params"] = json.loads(params)
        except ValueError:
            raise Lost("parameters over the log's limit")
        r["params"] = restore(r["params"])
    return r


def lines(f):
    """log lines; CloudWatch's JSON (one document, or one event per line) gives its events' messages"""
    first = f.readline()
    if first.lstrip().startswith("{"):
        text = first + f.read()
        try:
            docs = [json.loads(text)]
        except ValueError:
            docs = [json.loads(l) for l in text.split("\n") if l.strip()]
        for d in docs:
            for e in d.get("events", [d]):
                yield e.get("message", "")
        return
    yield first
    yield from f


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--routes", default="", help="only requests whose 'METHOD /path' matches")
    ap.add_argument("--per-action", type=int, default=0, metavar="N", help="at most N distinct requests per controller action, spread evenly (by hash, so a rerun picks the same ones)")
    a = ap.parse_args()
    seen, lost, total = {}, collections.Counter(), 0
    rx = re.compile(a.routes)
    for p in a.logs:
        f = sys.stdin if p == "-" else open(p, encoding="utf-8", errors="replace")
        for line in lines(f):
            m = LINE.search(line)
            if not m or not rx.search(f"{m.group(2)} {m.group(3)}"):
                continue
            total += 1
            try:
                r = parse(line)
            except Lost as e:
                lost[str(e)] += 1
                continue
            k = json.dumps([r["method"], r["path"], r["params"], r["user"], r["ua"]], sort_keys=True)
            s = seen.setdefault(k, dict(r, times=0, statuses=[]))
            s["times"] += 1
            if r["status"] not in s["statuses"]:
                s["statuses"].append(r["status"])
    rows = list(seen.items())
    if a.per_action:
        by = collections.defaultdict(list)
        for k, _ in rows:
            by[(seen[k]["controller"], seen[k]["action"])].append(k)
        keep = {k for ks in by.values() for k in sorted(ks, key=lambda k: hashlib.sha256(k.encode()).digest())[:a.per_action]}
        rows = [x for x in rows if x[0] in keep]
    for _, r in rows:
        r.pop("status")
        print(json.dumps(r, ensure_ascii=False))
    print(f"railslog: {total} requests, {len(seen)} distinct, {len(rows)} written; not replayable: "
          + (", ".join(f"{n} with {w}" for w, n in lost.most_common()) or "none"), file=sys.stderr)


if __name__ == "__main__":
    main()
