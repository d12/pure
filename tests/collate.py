#!/usr/bin/env python3
"""Check lib/collate.pure against glibc 2.26's own strxfrm (the collation RDS PostgreSQL keeps).

    docker run --rm --network none -i public.ecr.aws/amazonlinux/amazonlinux:2 python - dump < tools/collgen.py > DUMP
    python3 -I tests/collate.py DUMP      # from the repo root

Every random string of the dump, and every code point alone up to U+3400, must get the same bytes from collate.weight.
"""
import subprocess, sys
want, text = [], []
for l in open(sys.argv[1]):
    p = l.split()
    if p[0] == '=': s, k = p[1], p[2]
    else:
        cp = int(p[0], 16)
        if cp >= 0x3400 or cp in (10, 13): continue
        s, k = chr(cp).encode().hex(), p[1] if len(p) > 1 else '-'
    text.append(bytes.fromhex(s.replace('-', ''))); want.append(k.replace('-', ''))
src = 'lib/bytes.pure lib/utf8.pure lib/colldata.pure lib/collate.pure lib/sys.pure lib/sort.pure examples/collate.pure'.split()
got = []
for i in range(0, len(text), 2000):  # the output of one step is bounded
    r = subprocess.run(['build/pure', 'run'] + src + ['col.keys'], input=b'\n'.join(text[i:i + 2000]) + b'\n', capture_output=True)
    got += r.stdout.decode().splitlines()
    if r.returncode: sys.exit(r.stderr.decode())
bad = [i for i in range(len(want)) if i >= len(got) or got[i] != want[i]]
for i in bad[:5]: print(text[i], got[i] if i < len(got) else None, want[i])
print('%d strings, %d wrong' % (len(want), len(bad))); sys.exit(bool(bad))
