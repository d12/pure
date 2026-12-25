# The en_US.UTF-8 collation of glibc 2.26 (Amazon Linux 2; the one Amazon RDS and Aurora PostgreSQL keep for every
# version) as a table for lib/collate.pure.  Two steps, because the weights are read out of that glibc's strxfrm:
#   docker run --rm --network none -i public.ecr.aws/amazonlinux/amazonlinux:2 python - dump < tools/collgen.py > DUMP
#   python3 -I tools/collgen.py table DUMP > lib/colldata.pure
#   python3 -I tools/collgen.py cases DUMP   # what the dump says strxfrm gives for random strings: "HEXTEXT HEXKEY" lines
# DUMP: "CP HEXKEY" for each code point alone, then "= HEXTEXT HEXKEY" for random strings (the check).  `table` stops
# unless key() below, which lib/collate.pure mirrors, gives strxfrm's bytes on every one of them.
#
# glibc's locale sources carry "The FSF does not claim any copyright interest in the locale data contained in this file."
#
# Layout of colldata.blob: u32 n, n entries (u24 start, u8 kind, u32 data) covering [start, next start), then the pool.
#   kind 0  no weight in the locale: ignored but at the last level, where it counts once per UTF-8 byte
#   kind 1  data = pool offset << 8 | length of: u8 a, u8 b, u8 c, a bytes of level 1, b of level 2, c of level 3,
#           the rest its last-level mark ("" if none); a + b + c = 0: ignored but at the last level
#   kind 2  data = d: level 1 is the UTF-8 of cp - d and levels 2 and 3 are empty (Han)
import sys

def dump():  # Python 2.7, inside the container
    import locale, random
    locale.setlocale(locale.LC_ALL, 'en_US.UTF-8')
    def enc(c): return ('\\U%08x' % c).decode('unicode-escape').encode('utf-8')
    for c in list(range(1, 0xd800)) + list(range(0xe000, 0x110000)):
        k = locale.strxfrm(enc(c))
        print('%x %s' % (c, k.encode('hex')))
    random.seed(5)
    wide = list(range(32, 0x250)) + list(range(0x370, 0x530)) + list(range(0x2010, 0x2040)) + [
        0x1f525, 0x1f9d7, 0xfe0f, 0x200d, 0x3042, 0x6f22, 0x5b57, 0xd55c, 0x2764, 0xe01, 0x5d0, 0x627, 0x301]
    common = [ord(x) for x in "abcdeABCDE  -'.!?()#&/0123456789"]
    for i in range(6000):
        n = random.randint(0, 180 if i % 20 == 0 else 24)
        s = ''.join(enc(random.choice(common if random.random() < .75 else wide)) for _ in range(n))
        print('= %s %s' % (s.encode('hex') or '-', locale.strxfrm(s).encode('hex') or '-'))

if sys.argv[1] == 'dump': dump(); sys.exit()

keys, cases = {}, []
for l in open(sys.argv[2]):
    p = l.split()
    un = lambda h: b'' if h == '-' else bytes.fromhex(h)
    if p[0] == '=': cases.append((un(p[1]), un(p[2])))
    else: keys[int(p[0], 16)] = bytes.fromhex(p[1]) if len(p) > 1 else b''
if sys.argv[1] == 'cases':
    for s, k in cases: print(s.hex() or '-', k.hex() or '-')
    sys.exit()

def u(n): return chr(n).encode()
def shape(cp):  # an entry's value: ('none',), ('han', d) or ('w', l1, l2, l3, mark)
    k = keys[cp]
    if k == b'\1\1\1' + b'\1\xc2\xb6' * len(u(cp)): return ('none',)
    p = k.split(b'\1', 3)
    if len(p) == 3 and p[1] == p[2] == b'': return ('han', cp - ord(p[0].decode()))
    mark = p[3][1:] if len(p) == 4 and p[3] else b''
    assert b'\1' not in mark, hex(cp)
    return ('w', p[0], p[1], p[2], mark)

ents, pool, at, prev = [], bytearray(), {}, None
for cp in range(1, 0x110000):
    if 0xd800 <= cp < 0xe000: continue
    s = shape(cp)
    if s == prev: continue
    prev = s
    if s[0] == 'none': kind, data = 0, 0
    elif s[0] == 'han': kind, data = 2, s[1]
    else:
        b = bytes([len(s[1]), len(s[2]), len(s[3])]) + b''.join(s[1:])
        if b not in at:
            j = pool.find(b)
            if j < 0: j = len(pool); pool += b
            at[b] = j
        kind, data = 1, at[b] << 8 | len(b)
    ents.append((cp, kind, data))
blob = bytearray(len(ents).to_bytes(4, 'big'))
for cp, kind, data in ents: blob += cp.to_bytes(3, 'big') + bytes([kind]) + data.to_bytes(4, 'big')
blob += pool

def look(cp):
    lo, hi = 0, len(ents) - 1
    while lo < hi:
        m = (lo + hi + 1) // 2
        if ents[m][0] <= cp: lo = m
        else: hi = m - 1
    _, kind, d = ents[lo]
    if kind == 0: return None
    if kind == 2: return u(cp - d), b'', b'', b''
    b = bytes(pool[d >> 8:(d >> 8) + (d & 255)]); x, y, z = b[0], b[1], b[2]
    return b[3:3 + x], b[3 + x:3 + x + y], b[3 + x + y:3 + x + y + z], b[3 + x + y + z:]
# Level 2 (accents) compares a run of Latin and Greek backwards, and the scripts in these ranges forwards (found by
# pairing every weighted character with an e acute).
def fwd(cp): return 0x400 <= cp < 0x1e00 or 0x262c <= cp < 0x2d30 or 0x3400 <= cp < 0xa000
def key(s):
    if not s: return b''
    a, since, one, two, run, three, four = [], 0, b'', b'', [], b'', b''
    for ch in s:
        w = look(ord(ch))
        if w is None: four += b''.join(u((since if j == 0 else 0) + 1) + b'\xc2\xb6' for j in range(len(ch.encode()))); since = 0; continue
        if not (w[0] or w[1] or w[2]): four += u(since + 1) + w[3]; since = 0; continue
        one += w[0]; three += w[2]
        if fwd(ord(ch)): two += b''.join(run[::-1]) + w[1]; run = []
        else: run.append(w[1])
        if w[3]: four += u(since + 1) + w[3]; since = 0
        else: since += 1
    return b'\1'.join([one, two + b''.join(run[::-1]), three]) + (b'\1' + four if four else b'')
for s, k in cases: assert key(s.decode()) == k, s
assert len(cases) >= 6000

def lit(b):
    return ''.join(chr(c) if 32 <= c < 127 and c not in (34, 92) else '\\x%02x' % c for c in b)
print('; Generated by tools/collgen.py from the en_US.UTF-8 collation of glibc 2.26: do not edit.  %d ranges, %d pool bytes,' % (len(ents), len(pool)))
print('; %d bytes.  Layout and how to regenerate it: tools/collgen.py; lib/collate.pure reads it.' % len(blob))
print('(def colldata.blob () bytes "%s")' % lit(blob))
