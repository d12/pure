#!/usr/bin/env python3
"""Literals past 1 MB, where ARM64's adr and conditional branches stop reaching: read back, and jumped over by an if, a
loop and an and, in test and production code.  Runs build/pure, and build/pure-a64 under qemu-aarch64 when both exist (make arm64)."""
import os, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = "abcdefghij" * 130000
SRC = f"""; load: lib/bytes.pure
(def bl.far () bytes "{B}")
(test bl-far (and (== (len (bl.far)) 1300000) (== (bget (bl.far) 1299999 0) 106)))
(def bl.in (x) (+ x (if (> x 3) (bget "{B}" x 0) (< x -5) (len "{B[1:]}") 7)))
(test bl-in (and (== (bl.in 4) (+ 4 101)) (== (bl.in 0) 7) (== (bl.in -9) (- 1299999 9))))
(def bl.loop (x) (for i 0 x a 0 (+ a (if (band i 1) (bget "{B}" i 0) (len "{B[1:]}")))))
(test bl-loop (== (bl.loop 4) (+ 2599998 (+ 98 100))))
"""
cmds = [[os.path.join(ROOT, "build", "pure")]]
if shutil.which("qemu-aarch64") and os.path.exists(os.path.join(ROOT, "build", "pure-a64")):
    cmds.append(["qemu-aarch64", os.path.join(ROOT, "build", "pure-a64")])
with tempfile.TemporaryDirectory() as d:
    f = os.path.join(d, "big.pure")
    open(f, "w").write(SRC)
    for c in cmds:
        for prod in ("", "1"):
            env = dict(os.environ, PURE_CACHE="off", PURE_TEST_ONLY="bl-", **({"PURE_TEST_PROD": prod} if prod else {}))
            r = subprocess.run([*c, "test", f], capture_output=True, text=True, env=env)
            if r.returncode or "3 tests, 0 failed" not in r.stdout:
                sys.exit(f"bigliteral: {' '.join(c)} prod={prod or 0}: exit {r.returncode}\n{(r.stdout + r.stderr)[-800:]}")
print(f"bigliteral: ok on {len(cmds)} back end{'s' if len(cmds) > 1 else ''}")
