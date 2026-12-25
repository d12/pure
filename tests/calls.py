#!/usr/bin/env python3
"""pure calls (src/calls.c): answers in order, the definitions each depends on, and a trap that ends one call only."""
import os, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = """; load: lib/bytes.pure
(rec c.box (n int) (text bytes))
(def c.double (x) (* x 2))
(def c.loud ((b bytes)) bytes (. c.box text (new c.box 1 (bytes.concat b "!"))))
(def c.never (x) x)
(def c.main ((b bytes)) bytes
  (if (bytes.eq b "loud") (c.loud b)
      (bytes.eq b "trap") (bytes 8000000000 i 97)
      (bytes (+ (c.double (len b)) (if (== (len b) 99) (c.never 1) 0)) i 97)))
"""


def main():
    with tempfile.TemporaryDirectory() as d:
        f = os.path.join(d, "calls-check.pure")
        open(f, "w").write(SRC)
        inputs = [b"", b"loud", b"abc", b"trap", b"x" * 100000, b"loud"]
        r = subprocess.run([os.path.join(ROOT, "build", "pure"), "calls", f, "c.main"], capture_output=True,
                           input=b"".join(struct.pack("<I", len(x)) + x for x in inputs))
        o, at = r.stdout, 0
        if not o:
            sys.exit("calls: " + r.stderr.decode()[-500:])

        def frame():
            nonlocal at
            n = struct.unpack_from("<I", o, at)[0]
            at += 4 + n
            return o[at - n:at]
        names = [l.split(" ", 1)[1] for l in frame().decode().split("\n") if l]
        got = []
        for _ in inputs:
            ok, at = o[at], at + 1
            ans, bits = frame(), frame()
            got.append((ok, ans, {n for i, n in enumerate(names) if bits and bits[i >> 3] >> (i & 7) & 1}))
        want = [b"", b"loud!", b"a" * 6, None, b"a" * 200000, b"loud!"]
        bad = [(x[:8], g[:2], w) for x, g, w in zip(inputs, got, want) if (g[1] if g[0] else None) != w]
        for i, inside, outside in ((1, {"c.main", "c.loud", "c.box"}, {"c.double", "c.never"}), (2, {"c.main", "c.double"}, {"c.loud", "c.box", "c.never"})):
            if not inside <= got[i][2] or outside & got[i][2]:
                bad.append((inputs[i], sorted(n for n in got[i][2] if n.startswith("c."))))
        if r.returncode or at != len(o) or bad:
            sys.exit(f"calls: exit {r.returncode}, {bad}\n{r.stderr.decode()[-500:]}")
    print("calls: 6 inputs, one trap, dependencies exact: ok")


main()
