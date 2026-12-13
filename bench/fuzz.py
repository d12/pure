#!/usr/bin/env python3
"""Differential code generator fuzzer: random Pure programs (if, let, for, while, calls with up to
six arguments, arrays, bytes, records, every primitive, edge constants) must print the same result
under two compilers, e.g. a reference build and a changed one, or x86-64 and qemu-aarch64.

  python3 bench/fuzz.py REF NEW [FIRST [COUNT [deep]]]
  python3 bench/fuzz.py /tmp/pure-ref build/pure 1 2000
  python3 bench/fuzz.py build/pure "qemu-aarch64 build/pure-a64" 1 300 deep

Programs that time out or fail to load in both count as agreeing; a mismatch keeps its file."""
import os, random, shlex, subprocess, sys, tempfile
OPS = "+ - * / % band bor bxor shl shr min max == != < <= > >=".split()
LITS = [0, 1, -1, 2, 3, 5, 7, 63, 64, 65, -64, 255, 4095, 4096, -4095, -4096, 2**31 - 1, -2**31, 2**32, 2**63 - 1, -2**63, 0x5555555555555555, 0xff00]
class G:
    def __init__(s, r): s.r = r; s.n = 0
    def fresh(s): s.n += 1; return "v%d" % s.n
    def lit(s):
        r = s.r; return str(r.choice(LITS) if r.random() < 0.7 else r.randint(-1000, 1000))
    def e(s, env, d, fns):
        r = s.r
        if d <= 0 or r.random() < 0.15: return r.choice(env) if env and r.random() < 0.7 else s.lit()
        k = r.random()
        if k < 0.35: return "(%s %s %s)" % (r.choice(OPS), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.40: return "(%s %s)" % (r.choice(["neg", "not"]), s.e(env, d - 1, fns))
        if k < 0.48: return "(if %s %s %s)" % (s.e(env, d - 1, fns), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.52: return "(%s %s %s)" % (r.choice(["and", "or"]), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.60: v = s.fresh(); return "(let %s %s %s)" % (v, s.e(env, d - 1, fns), s.e(env + [v], d - 1, fns))
        if k < 0.68:
            i, a = s.fresh(), s.fresh(); hi = r.choice([str(r.randint(-2, 9)), "(band %s 7)" % s.e(env, d - 1, fns), str(r.randint(0, 6))])
            return "(for %s %s %s %s %s %s)" % (i, r.choice(["0", "1", "-2", "(band %s 3)" % s.e(env, 1, fns)]), hi, a, s.e(env, d - 1, fns), s.e(env + [i, a], d - 1, fns))
        if k < 0.74:
            i, a = s.fresh(), s.fresh()
            return "(while %s 0 %d %s %s %s %s)" % (i, r.randint(0, 9), a, s.e(env, d - 1, fns), s.e(env + [i, a], d - 1, fns), s.e(env + [i, a], d - 1, fns))
        if k < 0.86 and fns:
            f, np = r.choice(fns); return "(%s%s)" % (f, "".join(" " + s.e(env, d - 1, fns) for _ in range(np)))
        if k < 0.90:
            i = s.fresh(); return "(get (arr (band %s 7) %s %s) %s %s)" % (s.e(env, d - 1, fns), i, s.e(env + [i], d - 1, fns), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.93:
            i = s.fresh(); return "(bget (bytes (band %s 15) %s %s) %s %s)" % (s.e(env, d - 1, fns), i, s.e(env + [i], d - 1, fns), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.95: return '(bget "%s" %s %s)' % (r.choice(["", "a", "hello", "Zz9"]), s.e(env, d - 1, fns), s.e(env, d - 1, fns))
        if k < 0.97: return "(len (arr (band %s 7) %s 0))" % (s.e(env, d - 1, fns), s.fresh())
        if k < 0.975 and env: # a range test on one local: one unsigned compare
            v = r.choice(env); c = "(and (%s %s %s) (%s %s %s))" % (r.choice([">=", ">"]), v, s.lit(), r.choice(["<=", "<"]), v, s.lit())
            return r.choice(["(if %s %s %s)" % (c, s.e(env, d - 1, fns), s.e(env, d - 1, fns)), c, "(+ (%s 1 0) 0)" % ("if " + c)])
        if k < 0.985: # a counted loop over a block: unchecked reads, and products of the counter
            a, i, c, w = s.fresh(), s.fresh(), s.fresh(), s.fresh(); byte = r.random() < 0.5
            blk = "(%s (band %s 15) %s %s)" % ("bytes" if byte else "arr", s.e(env, d - 1, fns), w, s.e(env + [w], d - 1, fns))
            rd = "(%s %s %s %s)" % ("bget" if byte else "get", a, r.choice([i, i, "(+ %s 1)" % i]), s.e(env, 1, fns))
            mul = "(* %s %s)" % ((i, r.choice(env + [s.lit()]) if env else s.lit()) if r.random() < 0.5 else (r.choice(env + [s.lit()]) if env else s.lit(), i))
            body = "(+ %s (bxor %s %s))" % (c, rd, mul)
            if r.random() < 0.3: body = "(+ %s (get (arr (len %s) %s (+ %s %s)) %s 0))" % (body, a, w, w, mul, i)
            return "(let %s %s (for %s %s (len %s) %s %s %s))" % (a, blk, i, r.choice(["0", "0", "1", "-1"]), a, c, s.e(env, 1, fns), body)
        return "(. pt %s (new pt %s %s))" % (r.choice("xy"), s.e(env, d - 1, fns), s.e(env, d - 1, fns))

def prog(seed, deep):
    r = random.Random(seed); g = G(r); out = ["(rec pt (x int) (y int))"]; fns = []
    for k in range(r.randint(1, 6)):
        np = r.randint(0, 6); ps = ["p%d" % i for i in range(np)]
        out.append("(def f%d (%s) %s)" % (k, " ".join(ps), g.e(ps, r.randint(5, 8) if deep else r.randint(1, 5), fns)))
        fns.append(("f%d" % k, np))
    return "\n".join(out) + "\n", fns[-1]


def run(cmd, path, args, t):
    try: return subprocess.run(shlex.split(cmd) + ["run", path] + args, capture_output=True, text=True, timeout=t, env=dict(os.environ, PURE_CACHE="off")).stdout.strip()
    except subprocess.TimeoutExpired: return "timeout"

if __name__ == "__main__":
    ref, new = sys.argv[1], sys.argv[2]; first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 500; deep = len(sys.argv) > 5
    d = tempfile.mkdtemp(prefix="pure-fuzz-"); ok = bad = 0
    for seed in range(first, first + count):
        src, (f, np) = prog(seed, deep); r = random.Random(seed * 7 + 1)
        args = [f] + [str(r.choice(LITS + [r.randint(-50, 50)] * 5)) for _ in range(np)]
        path = os.path.join(d, "p%d.pure" % seed); open(path, "w").write(src)
        a, b = run(ref, path, args, 10), run(new, path, args, 30)
        if a == b: ok += 1; os.unlink(path)
        else: bad += 1; print("MISMATCH seed %d: %s %s: %s vs %s" % (seed, path, " ".join(args), a, b), flush=True)
    print("%d agree, %d differ" % (ok, bad)); sys.exit(bad != 0)
