#!/usr/bin/env python3
"""Generate a large Pure program for scale measurements, plus a file of single-definition edits.

usage: gen_scale.py OUT.pure OUT.edits [DEFS=100000] [TESTS=6000] [EDITS=200] [LAYERS=10] [REFACTOR=0] [HEAVY=0]

Definitions form LAYERS layers; each non-leaf calls two definitions of the layer below, so a call
into layer L executes up to 2^(L+1)-1 calls. Tests call a random definition of a random layer,
so trace sizes range from 1 to ~1000 definitions. Every edit replaces one definition with a new
body: three in four change a constant, one in four also retargets a callee (still acyclic).

REFACTOR (a fraction, default 0) of the edits instead rewrite a body into an equivalent one (operands
swapped, a let inlined, 3a written a+a+a), as an agent's refactoring would: early cutoff can skip their
reruns.  HEAVY (a fraction, default 0) of the tests call their definition 2,000 times in a loop, so
rerunning them costs milliseconds.  With both at 0 the output is byte-identical to earlier versions."""
import random, sys
out, edits = sys.argv[1], sys.argv[2]
ndefs, ntests, nedits, layers = [int(a) for a in (sys.argv[3:7] + ['100000', '6000', '200', '10'][len(sys.argv[3:7]):])]
refactor, heavy = [float(a) for a in (sys.argv[7:9] + ['0', '0'][len(sys.argv[7:9]):])]
rng2 = random.Random(2) # the extra draws, so the default output does not change
rng = random.Random(1)
w = ndefs // layers
def name(l, i): return f"f{l}_{i}"
def leaf(i, k):
    return [f"(+ (* x {k}) {i % 97})", f"(bxor (shl x {k % 13}) {k})", f"(for i 0 {k % 8 + 1} a x (+ (* a 3) i))",
            f"(if (< x {k}) (- {k} x) (band x {k * 7}))"][i % 4]
def leaf_eq(i, k): # equal to leaf(i, k) on every input
    return [f"(+ {i % 97} (* {k} x))", f"(bxor {k} (shl x {k % 13}))", f"(for i 0 {k % 8 + 1} a x (+ (+ a a) (+ a i)))",
            f"(if (>= x {k}) (band x {k * 7}) (- {k} x))"][i % 4]
def body_eq(l, i, k, a, b): # equal to body(l, i, k, a, b) on every input
    if l == 0: return leaf_eq(i, k)
    return [f"(+ ({b} (+ {i % 31} x)) ({a} (bxor {k} x)))", f"(max (- ({b} (* {k % 5 + 1} x)) {k}) ({a} x))",
            f"(bxor ({a} (+ {k} x)) ({b} ({a} (+ x {k}))))"][i % 3]
def body(l, i, k, a, b):
    if l == 0: return leaf(i, k)
    return [f"(+ ({a} (bxor x {k})) ({b} (+ x {i % 31})))", f"(max ({a} x) (- ({b} (* x {k % 5 + 1})) {k}))",
            f"(let y ({a} (+ x {k})) (bxor y ({b} y)))"][i % 3]
src, calls = [], {}
for l in range(layers):
    for i in range(w):
        k = rng.randrange(1, 1000)
        a, b = (name(l - 1, rng.randrange(w)), name(l - 1, rng.randrange(w))) if l else (None, None)
        calls[(l, i)] = (k, a, b)
        src.append(f"(def {name(l, i)} (x) {body(l, i, k, a, b)})")
for t in range(ntests):
    l, i = rng.randrange(layers), rng.randrange(w)
    arg = rng.randrange(1000)
    if heavy and rng2.random() < heavy: src.append(f"(test t{t} (bor 1 (for j 0 2000 a {arg} (bxor a ({name(l, i)} (+ a j))))))")
    else: src.append(f"(test t{t} (bor 1 ({name(l, i)} {arg})))")
open(out, "w").write("\n".join(src) + "\n")
eds = []
for e in range(nedits):
    l, i = rng.randrange(layers), rng.randrange(w)
    k, a, b = calls[(l, i)]
    if refactor and rng2.random() < refactor: eds.append(f"(def {name(l, i)} (x) {body_eq(l, i, k, a, b)})"); continue
    k += 1
    if l and e % 4 == 3: a = name(l - 1, rng.randrange(w))
    eds.append(f"(def {name(l, i)} (x) {body(l, i, k, a, b)})")
open(edits, "w").write("\n".join(eds) + "\n")
