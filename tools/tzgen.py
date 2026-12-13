#!/usr/bin/env python3
"""Generate lib/tzdata.pure: the IANA time zone database as one Pure bytes literal.

    python3 tools/tzgen.py [ZONEINFO_DIR] > lib/tzdata.pure

Reads the compiled TZif files (RFC 8536) of every zone and link under ZONEINFO_DIR (default
/usr/share/zoneinfo; its tzdata.zi names the release), keeps each zone's transitions up to the point
where its POSIX footer rule takes over (the rule answers every later instant, so nothing is cut off in
2037), deduplicates identical zones, and checks the encoding against Python's zoneinfo before writing.
Layout (big-endian; read by lib/tz.pure):

  header   u32 nnames, u32 names-pool offset, u32 index offset
  index    nnames x (u32 name offset, u8 name length, u32 zone offset), sorted by name bytes
  zone     u8 ntypes, u16 ntrans, u8 rule (0: none, the last type holds; 1: DST rule), u16 transitions' offset in the zone
           [rule 1: u8 std type, u8 dst type, start (u8 month, u8 week, u8 weekday, i32 seconds), end (same)]
           ntypes x (i32 utoff seconds, u8 isdst, u8 abbr offset, u8 abbr length), abbr pool (u8 length, bytes)
           ntrans x i64 transition (unix seconds), ntrans x u8 type index
  before the first transition type 0 holds (RFC 8536)
"""
import os, re, struct, sys, random, datetime, zoneinfo

ROOT = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/zoneinfo'

def version():
    try:
        for line in open(os.path.join(ROOT, 'tzdata.zi')):
            m = re.match(r'# version (\S+)', line)
            if m: return m.group(1)
    except OSError: pass
    return 'unknown'

def names():
    out = []
    for dp, dn, fn in os.walk(ROOT):
        dn[:] = [d for d in dn if d not in ('posix', 'right')]
        for f in fn:
            p = os.path.join(dp, f); n = os.path.relpath(p, ROOT)
            if n.endswith(('.tab', '.zi', '.list')) or f in ('leapseconds', 'leap-seconds.list', 'posixrules', 'SECURITY', 'Factory', 'localtime'): continue
            if open(p, 'rb').read(4) == b'TZif': out.append(n)
    return sorted(out)

def tzif(path):
    b = open(path, 'rb').read()
    def hdr(o):
        return struct.unpack('>6I', b[o + 20:o + 44])
    isut, isstd, leap, timecnt, typecnt, charcnt = hdr(0)
    o = 44 + timecnt * 5 + typecnt * 6 + charcnt + leap * 8 + isstd + isut  # skip v1 data
    isut, isstd, leap, timecnt, typecnt, charcnt = hdr(o); o += 44
    times = list(struct.unpack('>%dq' % timecnt, b[o:o + 8 * timecnt])); o += 8 * timecnt
    idx = list(b[o:o + timecnt]); o += timecnt
    types = []
    for i in range(typecnt):
        utoff, dst, ai = struct.unpack('>iBB', b[o:o + 6]); o += 6; types.append((utoff, dst, ai))
    chars = b[o:o + charcnt]; o += charcnt + leap * 12 + isstd + isut
    footer = b[o:].split(b'\n')[1].decode()
    types = [(u, d, chars[a:chars.index(b'\0', a)].decode()) for u, d, a in types]
    return times, idx, types, footer

def posix(s):
    """POSIX TZ string -> (std (off, 0, abbr), dst (off, 1, abbr) or None, start, end); off is seconds east."""
    p = [0]
    def abbr():
        if s[p[0]] == '<':
            e = s.index('>', p[0]); a = s[p[0] + 1:e]; p[0] = e + 1; return a
        m = re.match(r'[A-Za-z]+', s[p[0]:]); p[0] += m.end(); return m.group(0)
    def hms():
        m = re.match(r'([+-]?)(\d+)(?::(\d+))?(?::(\d+))?', s[p[0]:]); p[0] += m.end()
        v = int(m.group(2)) * 3600 + int(m.group(3) or 0) * 60 + int(m.group(4) or 0)
        return -v if m.group(1) == '-' else v
    def rule():
        m = re.match(r'M(\d+)\.(\d)\.(\d)', s[p[0]:]); assert m, s; p[0] += m.end()
        t = 7200
        if p[0] < len(s) and s[p[0]] == '/': p[0] += 1; t = hms()
        return (int(m.group(1)), int(m.group(2)), int(m.group(3)), t)
    sa = abbr(); so = -hms()
    if p[0] == len(s): return (so, 0, sa), None, None, None
    da = abbr(); do = so + 3600
    if s[p[0]] != ',': do = -hms()
    assert s[p[0]] == ','; p[0] += 1; st = rule(); assert s[p[0]] == ','; p[0] += 1; en = rule(); assert p[0] == len(s), s
    return (so, 0, sa), (do, 1, da), st, en

def days_from_civil(y, m, d):
    return datetime.date(y, m, d).toordinal() - 719163

def rule_day(y, r):  # day number (days since 1970-01-01) of rule r = (month, week, weekday, t) in year y
    mo, w, wd, t = r
    first = days_from_civil(y, mo, 1); fw = (first + 4) % 7
    d = first + (wd - fw) % 7 + (w - 1) * 7
    nd = days_from_civil(y + (mo == 12), mo % 12 + 1, 1)
    while d >= nd: d -= 7
    return d

def rule_edges(z, y):  # the UTC instants DST starts and ends in year y
    so, do = z['types'][z['std']][0], z['types'][z['dst']][0]
    return rule_day(y, z['start']) * 86400 + z['start'][3] - so, rule_day(y, z['end']) * 86400 + z['end'][3] - do

def year_of(s): return datetime.date.fromordinal(719163 + s // 86400).year

def rule_type(z, s):  # index of the type the rule gives at unix second s
    std, dst = z['std'], z['dst']
    a, b = rule_edges(z, year_of(s + z['types'][std][0]))
    on = (a <= s < b) if a < b else (s < b or s >= a)
    return dst if on else std

def lookup(z, s):  # the model of tz.type in lib/tz.pure
    tr = z['trans']; n = sum(1 for t, _ in tr if t <= s)
    if n == 0: return 0
    if n == len(tr) and z['rule']: return rule_type(z, s)
    return tr[n - 1][1]

def build(name):
    times, idx, types, footer = tzif(os.path.join(ROOT, name))
    std, dst, st, en = posix(footer)
    ts = list(types); trans = list(zip(times, idx))
    def ti(t):
        if t not in ts: ts.append(t)
        return ts.index(t)
    z = {'types': ts, 'trans': trans, 'rule': dst is not None}
    if dst is not None:
        z.update(std=ti(std), dst=ti(dst), start=st, end=en)
        # drop explicit transitions the rule reproduces: from the end, while the rule agrees on both sides
        while len(trans) >= 2:
            t, k = trans[-1]; pt, pk = trans[-2]
            if ts[k] != ts[rule_type(z, t)] or ts[pk] != ts[rule_type(z, t - 1)] or ts[pk] != ts[rule_type(z, pt)]: break
            edges = [e for y in range(year_of(pt) - 1, year_of(t) + 2) for e in rule_edges(z, y) if pt < e < t]
            if any(ts[rule_type(z, e)] != ts[pk] for e in edges): break
            trans.pop()
    else:
        if trans: assert ts[trans[-1][1]] == std, (name, ts[trans[-1][1]], std)
        elif ts[0] != std: ts.insert(0, std)  # no transitions: type 0 must be the footer's
    return z

def enc(z):
    ts = z['types']; pool = b''; offs = []
    for u, d, a in ts:
        ab = a.encode(); i = pool.find(bytes([len(ab)]) + ab)
        if i < 0: i = len(pool); pool += bytes([len(ab)]) + ab
        offs.append(i)
    out = struct.pack('>BHBH', len(ts), len(z['trans']), 1 if z['rule'] else 0, 0)
    if z['rule']:
        out += struct.pack('>BB', z['std'], z['dst'])
        for r in (z['start'], z['end']): out += struct.pack('>BBBi', *r)
    tbl = b''.join(struct.pack('>iBBB', u, d, 0, len(a.encode())) for u, d, a in ts)
    base = len(out) + len(tbl)  # abbr offset: from the zone record's start, so u8 must fit
    tbl = b''.join(struct.pack('>iBBB', u, d, base + o + 1, len(a.encode())) for (u, d, a), o in zip(ts, offs))
    assert base + len(pool) < 256
    out = out[:4] + struct.pack('>H', base + len(pool)) + out[6:]
    return out + tbl + pool + b''.join(struct.pack('>q', t) for t, _ in z['trans']) + bytes(k for _, k in z['trans'])

def check(name, z, rnd):
    zi = zoneinfo.ZoneInfo(name)
    times, _, _, _ = tzif(os.path.join(ROOT, name))
    pts = [t + d for t in times for d in (-1, 0, 1)]
    pts += [rnd.randrange(-2208988800, 4102444800) for _ in range(400)]  # 1900-2100
    pts += [days_from_civil(y, 1, 1) * 86400 + rnd.randrange(0, 366 * 86400) for y in range(2030, 2100) for _ in range(4)]
    for s in pts:
        if not -62135596800 + 86400 * 2 < s < 253402300799 - 86400 * 2: continue
        u, d, a = z['types'][lookup(z, s)]
        dt = datetime.datetime.fromtimestamp(s, datetime.timezone.utc).astimezone(zi)
        want = int(dt.utcoffset().total_seconds())
        if u != want or a != dt.tzname(): raise SystemExit('%s at %d: got %r want %d %s' % (name, s, (u, d, a), want, dt.tzname()))

def lit(b):
    out = []
    for c in b:
        if c == 34: out.append('\\"')
        elif c == 92: out.append('\\\\')
        elif 32 <= c < 127: out.append(chr(c))
        else: out.append('\\x%02x' % c)
    return ''.join(out)

def main():
    rnd = random.Random(1); ns = names(); zones = {}; recs = []; which = {}
    for n in ns:
        z = build(n); e = enc(z); check(n, z, rnd)
        if e not in zones: zones[e] = len(recs); recs.append(e)
        which[n] = zones[e]
    nb = sorted((n.encode() for n in ns))
    pool = b''.join(nb)
    hdr = 12; index_off = hdr; names_off = index_off + 9 * len(nb); zone_off = names_off + len(pool)
    zoff = []; o = zone_off
    for r in recs: zoff.append(o); o += len(r)
    index = b''; po = 0
    for n in nb:
        index += struct.pack('>IBI', names_off + po, len(n), zoff[which[n.decode()]]); po += len(n)
    blob = struct.pack('>III', len(nb), names_off, index_off) + index + pool + b''.join(recs)
    ntr = sum(struct.unpack('>H', r[1:3])[0] for r in recs)
    print('; Generated by tools/tzgen.py from tzdata %s (%s): do not edit.  %d names, %d distinct zones, %d transitions,'
          % (version(), ROOT, len(nb), len(recs), ntr))
    print('; %d bytes.  The layout is in tools/tzgen.py; lib/tz.pure reads it.  Regenerate to move to a new tzdata release:' % len(blob))
    print(';   python3 tools/tzgen.py > lib/tzdata.pure')
    print('; A test that reads a zone depends on this whole literal, so a new release reruns every zone test.')
    print('(def tzdata.version () bytes "%s")' % version())
    print('(def tzdata.blob () bytes "%s")' % lit(blob))
    sys.stderr.write('%d names, %d zones, %d transitions, %d bytes\n' % (len(nb), len(recs), ntr, len(blob)))

main()
