#!/usr/bin/env python3
"""Checks tools/railslog.py's reading of log lines and `pure query --changes` (docs/shadow-replay.md):  python3 tests/shadow.py"""
import os, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import railslog, shadow

L = "[r-1] method=POST path=/api/x/3 controller=X action=y status=200 duration=1.0 db=0.1 "
r = railslog.parse(L + 'user=7 params={"body":"abc...(6 chars)","n":[1,2]}')
assert (r["id"], r["method"], r["path"], r["user"], r["status"]) == ("r-1", "POST", "/api/x/3", 7, 200)
assert r["params"] == {"body": "abc~~~", "n": [1, 2]}
r = railslog.parse(L + 'user=-1 ua=Mozilla/5.0 (X; Y) Z error=\'E: m\' params={"q":"a b"}')
assert r["ua"] == "Mozilla/5.0 (X; Y) Z" and r["user"] == -1 and r["params"] == {"q": "a b"}
assert railslog.parse(L + "user=7")["params"] == {} and railslog.parse("Sidekiq: done") is None
for lost in ('{"t":"[FILTERED]"}', '{"ids":[1,"...(12 items)"]}', '{"a":"b...(900 chars)'):
    try:
        railslog.parse(L + "params=" + lost)
        raise SystemExit(f"not refused: {lost}")
    except railslog.Lost:
        pass

files = ["lib/bytes.pure", "lib/table.pure", "lib/time.pure", "lib/pgcopy.pure", "examples/query.pure"]
with tempfile.TemporaryDirectory() as d:
    open(d + "/c", "w").write("")
    run = lambda *a: subprocess.run([ROOT + "/build/pure", *a], cwd=ROOT, capture_output=True, text=True)
    p = run("load", *files, "--db", d + "/db", "--rows", f"shop.row={d}/c")
    assert p.returncode == 0, p.stdout + p.stderr
    p = run("query", *files, "--db", d + "/db", "--changes", 'd', '(db-put (db-put d "a" "xy") "b" "")', '(db-del (db-put d "a" "x") "a")', "(+ 1 2)")
    out = p.stdout.split("\n")
    assert out[0] == out[2] == "[]" and out[3] == "3", p.stdout + p.stderr
    assert shadow.changed(out[1]) == {b"a": b"xy", b"b": b""}, out[1]
    w = shadow.Console([ROOT + "/" + f for f in files], d + "/db", [], d)  # the long-lived one the comparison asks
    assert shadow.changed(w.one('(db-put d "a" "xy")')) == {b"a": b"xy"} and w.one("(+ 1 2)") == "3"
    try:
        w.one("(nothing)")
        raise SystemExit("not refused: (nothing)")
    except RuntimeError:
        pass
    assert w.one("(+ 2 2)") == "4"
    w.p.stdin.close()
    w.p.wait()
print("shadow: ok")
