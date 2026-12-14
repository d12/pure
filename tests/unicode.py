#!/usr/bin/env python3
"""Check lib/norm.pure, lib/grapheme.pure and lib/emoji.pure against Unicode's own test files and Python.

    python3 -I tests/unicode.py [UCD_DIR]      # from the repo root; downloads the files into UCD_DIR (default /tmp/ucd)

  - NormalizationTest.txt (19,000+ strings) plus 20,000 random strings: nfc, nfd, nfkc, nfkd, strip-marks and ascii
    byte-identical to Python's unicodedata (and the same "drop Mn" / "drop non-ASCII" steps);
  - GraphemeBreakTest.txt: every break position (1,187 cases);
  - emoji-test.txt: every fully qualified, minimally qualified and component line is exactly one emoji; unqualified
    single code points (text presentation) are none.
Also the command that regenerates the data tables: tools/normgen.py and tools/graphemegen.py UCD_DIR.
"""
import os, random, re, subprocess, sys, tempfile, unicodedata as u, urllib.request
from collections import Counter

V = u.unidata_version
D = sys.argv[1] if len(sys.argv) > 1 else '/tmp/ucd'
os.makedirs(D, exist_ok=True)
for path in ['NormalizationTest.txt', 'auxiliary/GraphemeBreakTest.txt', 'auxiliary/GraphemeBreakProperty.txt',
             'emoji/emoji-data.txt', 'DerivedCoreProperties.txt']:
    f = os.path.join(D, os.path.basename(path))
    if not os.path.exists(f): urllib.request.urlretrieve('https://www.unicode.org/Public/%s/ucd/%s' % (V, path), f)
f = os.path.join(D, 'emoji-test.txt')
if not os.path.exists(f):
    urllib.request.urlretrieve('https://www.unicode.org/Public/emoji/%s/emoji-test.txt' % V.rsplit('.', 1)[0], f)
PURE = os.path.abspath('build/pure'); T = tempfile.mkdtemp(); bad = 0

def run(src, entry, lines):
    p = os.path.join(T, entry.split('.')[0] + '.pure'); open(p, 'w').write(src)
    r = subprocess.run([PURE, 'run', p, entry], input='\n'.join(lines).encode(), capture_output=True)
    if r.returncode: sys.exit(r.stderr.decode())
    return r.stdout.decode('utf8').split('\n')

# normalization
lines = []
for l in open(os.path.join(D, 'NormalizationTest.txt'), encoding='utf8'):
    if l[0] in '#@' or not l.strip(): continue
    lines.append(''.join(chr(int(x, 16)) for x in l.split(';')[0].split()))
random.seed(1)
pools = [range(0x20, 0x7f), range(0xa0, 0x250), range(0x300, 0x370), range(0x1100, 0x1200), range(0xac00, 0xac40),
         range(0x1e00, 0x1f00), range(0xfb00, 0xfb50), range(0x2460, 0x2480), range(0x3000, 0x3100), range(0x900, 0x980),
         range(0xb00, 0xb80)]
for _ in range(20000): lines.append(''.join(chr(random.choice(random.choice(pools))) for _ in range(random.randint(1, 12))))
lines = [s for s in lines if not re.search('[\n\r\t]', s)]
out = run('''; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/norm.pure
(rec nt.in (stdin bytes)) (rec nt.out (out bytes) (code int))
(def nt.one ((s bytes) k) bytes (if (== k 0) (norm.nfc s) (if (== k 1) (norm.nfd s) (if (== k 2) (norm.nfkc s) (if (== k 3) (norm.nfkd s) (if (== k 4) (norm.strip-marks s) (norm.ascii s)))))))
(def nt.main ((x nt.in)) nt.out (let ls (sys.lines (. nt.in stdin x))
  (new nt.out (text.join (arr (len ls) i (text.join (arr 6 k (nt.one (get ls i "") k)) "\\t")) "\\n") 0)))
''', 'nt.main', lines)
def strip(s): return ''.join(c for c in u.normalize('NFKD', s) if u.category(c) != 'Mn')
n = 0
for s, o in zip(lines, out):
    want = [u.normalize(f, s) for f in ('NFC', 'NFD', 'NFKC', 'NFKD')] + [strip(s), re.sub('[^\x00-\x7f]', '', strip(s))]
    if o.split('\t') != want:
        n += 1
        if n < 5: print('norm', repr(s), o.split('\t'), want)
print('normalization: %d strings, %d differ from Python' % (len(lines), n)); bad += n

# grapheme breaks
cases = []
for l in open(os.path.join(D, 'GraphemeBreakTest.txt'), encoding='utf8'):
    l = l.split('#')[0].strip()
    if not l: continue
    toks = l.split(); cps = []; brk = []
    for i, t in enumerate(toks):
        if t in ('÷', '×'): continue
        cps.append(int(t, 16)); brk.append('1' if toks[i - 1] == '÷' else '0')
    if not any(0xd800 <= c < 0xe000 for c in cps): cases.append((cps, ''.join(brk)))
out = run('''; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/utf8.pure lib/grapheme.pure
(rec gb.in (stdin bytes)) (rec gb.out (out bytes) (code int))
(def gb.cps ((s bytes)) (arr int) (let w (sys.words s) (arr (len w) i (text.parse-radix (get w i "") 16))))
(def gb.main ((x gb.in)) gb.out (let ls (sys.lines (. gb.in stdin x))
  (new gb.out (text.join (arr (len ls) i (let b (grapheme.breaks (gb.cps (get ls i ""))) (bytes (len b) j (+ 48 (get b j 0))))) "\\n") 0)))
''', 'gb.main', [' '.join('%x' % c for c in cps) for cps, _ in cases])
n = sum(1 for (_, w), o in zip(cases, out) if w != o)
print('grapheme breaks: %d cases, %d wrong' % (len(cases), n)); bad += n

# emoji
rows = []
for l in open(os.path.join(D, 'emoji-test.txt'), encoding='utf8'):
    if l[0] == '#' or not l.strip(): continue
    cps, rest = l.split(';'); rows.append((''.join(chr(int(x, 16)) for x in cps.split()), rest.split('#')[0].strip()))
out = run('''; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/emoji.pure
(rec em.in (stdin bytes)) (rec em.out (out bytes) (code int))
(def em.main ((x em.in)) em.out (let ls (sys.lines (. em.in stdin x))
  (new em.out (text.join (arr (len ls) i (let s (get ls i "") (if (and (emoji.only s) (== (emoji.count s) 1)) "1" "0"))) "\\n") 0)))
''', 'em.main', [s for s, _ in rows])
c = Counter(); n = 0
for (s, st), o in zip(rows, out):
    single = len(s) == 1 or (len(s) == 2 and s[1] == '️')
    if st == 'unqualified' and not single: continue  # unqualified ZWJ sequences: still one emoji (the gem's REGEX agrees)
    ok = o == ('0' if st == 'unqualified' else '1'); c[st] += 1
    if not ok:
        n += 1
        if n < 5: print('emoji', st, [hex(ord(x)) for x in s], o)
print('emoji: %s; %d wrong' % (dict(c), n)); bad += n
sys.exit(1 if bad else 0)
