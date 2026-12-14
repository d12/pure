#!/usr/bin/env python3
"""src/brotli.c against Google's decoder (pip install brotli): every quality on generated inputs (random bytes,
slices and splices of repository files, runs, small alphabets, HTML-like tokens, up to 3 MB), once optimised and
once under ASan and UBSan; then sizes and times against the in-tree deflate on the files named.  `make brotli-check`
Usage: brotli-check.py [N] [FILE...]   (N inputs per build, default 300)"""
import os, random, subprocess, sys, tempfile
try:
    import brotli
except ImportError:
    sys.exit("brotli-check: needs Python's brotli module (pip install brotli)")
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
tmp = tempfile.mkdtemp(prefix="brotli-check-")
def build(name, flags):
    out = os.path.join(tmp, name)
    subprocess.run(["cc", "-w", *flags, "-o", out, os.path.join(root, "tests/brotli-check.c")], check=True)
    return out
fast, san = build("fast", ["-O2"]), build("san", ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
srcs = [open(os.path.join(root, p), "rb").read() for p in ["src/codegen.c", "docs/design.md", "framework/ui.js", "README.md"]]
n = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else 300
files = [a for a in sys.argv[1:] if not a.isdigit()]
def gen(r):
    k = r.random()
    if k < 0.15: return r.randbytes(r.randint(0, 5000))
    if k < 0.35: s = r.choice(srcs); a = r.randint(0, len(s)); return s[a:a + r.randint(0, 200000)]
    if k < 0.5: return bytes(r.choice(b"ab") for _ in range(r.randint(0, 30000)))
    if k < 0.65: return b"".join(r.choice([b'<div class="x">', b"</div>", b"hello ", b"\n", bytes([r.randint(0, 255)])]) for _ in range(r.randint(0, 20000)))
    if k < 0.75: return bytes([r.randint(0, 3)]) * r.randint(0, 3000000)
    s = r.choice(srcs); return b"".join(s[(j := r.randint(0, len(s) - 100)):j + r.randint(1, 100)] for _ in range(r.randint(1, 3000)))
bad = 0
for exe, count in ((fast, n), (san, n // 3)):
    r = random.Random(7 if exe == fast else 8)
    for i in range(count):
        d, q = gen(r), r.randint(0, 11); inp, out = os.path.join(tmp, "in"), os.path.join(tmp, "out.br")
        open(inp, "wb").write(d)
        p = subprocess.run([exe, inp, str(q), out], capture_output=True, text=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
        if p.returncode: print(f"CRASH quality {q}, {len(d)} bytes:\n{p.stderr[-2000:]}"); bad += 1; continue
        try: ok = brotli.decompress(open(out, "rb").read()) == d
        except Exception: ok = False
        if not ok: keep = os.path.join(tmp, f"bad{bad}"); open(keep, "wb").write(d); print(f"MISMATCH quality {q}: input kept in {keep}"); bad += 1
    print(f"{'asan+ubsan' if exe == san else 'O2'}: {count} inputs decoded by Google's brotli, {bad} bad so far")
hz = os.path.join(tmp, "hz")
open(hz + ".c", "w").write('#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <stdint.h>\n#include <time.h>\n'
    'typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int64_t i64; static u64 *arena_ctl;\n'
    f'#include "{root}/src/deflate.c"\n'
    'int main(int c, char **v) { FILE *f = fopen(v[1], "rb"); fseek(f, 0, 2); long n = ftell(f); rewind(f); u8 *s = malloc(n + 1), *o = malloc(2 * n + 65536);'
    ' if (fread(s, 1, n, f) != (size_t)n) return 2; struct timespec a, b; size_t m = 0; clock_gettime(CLOCK_MONOTONIC, &a);'
    ' for (int r = 0; r < 20; r++) m = zl_deflate(s, n, atoi(v[2]), o); clock_gettime(CLOCK_MONOTONIC, &b);'
    ' printf("%zu %.3f\\n", m + 18, ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 20); return 0; }\n')
subprocess.run(["cc", "-O2", "-w", "-o", hz, hz + ".c"], check=True)
for f in files:
    d = open(f, "rb").read(); row = [f"{os.path.basename(f)} {len(d)} B:"]
    for lv in (1, 6, 9): sz, ms = subprocess.run([hz, f, str(lv)], capture_output=True, text=True).stdout.split(); row.append(f"gzip-{lv} {sz} {ms} ms")
    for q in (1, 3, 5, 11):
        e = subprocess.run([fast, f, str(q), os.path.join(tmp, "t.br"), "20"], capture_output=True, text=True).stderr.split()
        row.append(f"br-{q} {e[2]} {e[3]} ms")
    print(" | ".join(row))
sys.exit(1 if bad else 0)
