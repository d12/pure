#!/usr/bin/env python3
"""JSON shapes for Pure from TypeScript interfaces (crux-app-pure/README.md).

Reads a TypeScript file of `export interface NAME { field: type; ... }` declarations (read-only), such as the
serializer types a Rails app generates for its front end, and writes one Pure file with, for each interface
reachable from the ones named (through fields and arrays):

  (rec S.NAME (field T) ...)          every field, parents' first (extends is flattened)
  (def S.NAME.default () S.NAME ...)  nulls, false, 0, "", empty arrays; nested shapes their own default
  (def S.NAME.fields ((r S.NAME)) json.fields ...)  its members in declaration order, to extend with json.f+
  (def S.NAME.json ((r S.NAME)) json ...)  the object

so a handler fills a shape with (with S.NAME (S.NAME.default) (field value)...) and writes (S.NAME.json r): every
field the front end's type names is present, with the right JSON type, whatever the handler sets.

Types (lib/json.pure's conventions):
  number                int          number | null    int, json.none is null
  boolean               int 0/1      boolean | null   int, json.none is null
  string, "a" | "b"     bytes        string | null    bytes, "" is null
  number[]              (arr int)    string[]         (arr bytes)
  anything else         json         (an interface, an array of them, any, objects, records): built by the caller
With --dec IFACE.FIELD, a number with a fraction is an exact decimal (dec, lib/decimal.pure), written with
dec.format; a nullable or optional one is option<dec> (none is null).  --num IFACE.FIELD keeps it as its JSON text.
With --options, a nullable or optional number, boolean or string is option<int> / option<bytes> (lib/list.pure):
none is null, so 0, false and "" stay values.
An optional field (name?: T) is left out of the object when it holds null (json.none, "", or json null).

  tools/tsshapes.py TYPES.ts NAME... -o OUT.pure [--prefix S.]
"""
import argparse, re, sys

def strip_comments(src):
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    return re.sub(r'//[^\n]*', '', src)

def parse(src):
    src = strip_comments(src)
    out = {}
    for m in re.finditer(r'export\s+interface\s+(\w+)(?:\s+extends\s+([\w\s,<>"|]+?))?\s*\{', src):
        name, ext = m.group(1), m.group(2)
        i, depth = m.end(), 1
        while depth:
            c = src[i]; depth += (c == '{') - (c == '}'); i += 1
        body = src[m.end():i - 1]
        fields, j, buf, depth = [], 0, '', 0
        for c in body:  # split on ; at depth 0
            if c in '{(<[': depth += 1
            if c in '})>]': depth -= 1
            if c in ';\n' and depth == 0:
                if buf.strip(): fields.append(buf.strip())
                buf = ''
            else: buf += c
        if buf.strip(): fields.append(buf.strip())
        fs = []
        for f in fields:
            fm = re.match(r'(\w+)(\??)\s*:\s*(.+)$', f, re.S)
            if not fm: continue
            fs.append((fm.group(1), fm.group(2) == '?', ' '.join(fm.group(3).split())))
        parents = [p.strip() for p in ext.split(',')] if ext else []
        out[name] = (parents, fs)
    return out

def classify(t, known):
    alts = [a.strip() for a in t.split('|')]
    nullable = 'null' in alts
    alts = [a for a in alts if a not in ('null', 'undefined')]
    if not alts: return ('json', None, True)
    if all(re.fullmatch(r'"[^"]*"', a) for a in alts): return ('str', None, nullable)
    if len(alts) == 1:
        a = alts[0]
        if a == 'number': return ('int', None, nullable)
        if a == 'boolean': return ('bool', None, nullable)
        if a == 'string': return ('str', None, nullable)
        if a == 'number[]': return ('ints', None, nullable)
        if a == 'string[]': return ('strs', None, nullable)
        if a in known: return ('obj', a, nullable)
        if a.endswith('[]'): return ('arr', a[:-2] if a[:-2] in known else None, nullable)
    return ('json', None, nullable)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('types'); ap.add_argument('names', nargs='+'); ap.add_argument('-o', required=True)
    ap.add_argument('--prefix', default='S.')
    ap.add_argument('--num', action='append', default=[], help='IFACE.FIELD: a number with a fraction, kept as its JSON text (bytes; "" is null)')
    ap.add_argument('--dec', action='append', default=[], help='IFACE.FIELD: a number with a fraction as an exact decimal (lib/decimal.pure dec; nullable: option<dec>)')
    ap.add_argument('--options', action='store_true', help='nullable/optional scalars as option<int>/option<bytes> (load lib/list.pure)')
    ap.add_argument('--plain-id', action='append', default=[], help='IFACE: its id is an ordinary field (sorted by name), not a Blueprinter identifier')
    ap.add_argument('--opt', action='append', default=[], help='IFACE.FIELD: this nullable scalar only, as with --options (null and "" differ); an optional string: none is left out, (some "") is null')
    ap.add_argument('--null', action='append', default=[], help='IFACE.FIELD: a field the type declares non-null that the app can still send as null (e.g. a dup\'s cleared timestamp)')
    ap.add_argument('--present', action='append', default=[], help='IFACE.FIELD: an optional field this interface always has (null when empty), e.g. one a parent marks optional')
    ap.add_argument('--optional', action='append', default=[], help='IFACE.FIELD: a field the type declares as always sent that some endpoints leave out (left out when null)')
    a = ap.parse_args()
    nums, decs, nulls = set(a.num), set(a.dec), set(a.null)
    def kind(n, f, t):
        c = classify(t, ifs)
        if f'{n}.{f}' in nulls: c = (c[0], c[1], True)
        return ('num', None, c[2]) if f'{n}.{f}' in nums else ('dec', None, c[2]) if f'{n}.{f}' in decs else c
    ifs = parse(open(a.types).read())
    for n in a.names:
        if n not in ifs: sys.exit(f'tsshapes: no interface {n}')

    def flat(n, seen=()):
        parents, fs = ifs[n]
        out = []
        for p in parents:
            if p in ifs and p not in seen: out += flat(p, seen + (n,))
        names = {f[0] for f in fs}
        # Blueprinter writes the identifier (a leading id), then every field and association by name (bytes)
        allf = [f for f in out if f[0] not in names] + fs
        lead = bool(allf) and allf[0][0] == 'id' and n not in a.plain_id
        fs = sorted(allf, key=lambda f: (not (lead and f[0] == 'id'), f[0].encode()))
        return [(f, False if f'{n}.{f}' in a.present else (True if f'{n}.{f}' in a.optional else o), t) for f, o, t in fs]

    order, state = [], {}
    def visit(n):  # dependencies first; a cycle is broken by defaulting that field to null
        if state.get(n) == 2: return
        state[n] = 1
        for fname, opt, t in flat(n):
            k, ref, _ = classify(t, ifs)
            if k in ('obj', 'arr') and ref and state.get(ref) is None: visit(ref)
        state[n] = 2; order.append(n)
    for n in a.names: visit(n)

    P = a.prefix
    lines = ['; load: lib/bytes.pure ' + ('lib/list.pure ' if a.options or a.opt or decs else '') + 'lib/json.pure' + (' lib/decimal.pure' if decs else ''),
             f'; Generated by tools/tsshapes.py from {a.types} ({", ".join(a.names)}): do not edit by hand, regenerate.', '']
    ty = {'dec': 'dec', 'num': 'bytes', 'int': 'int', 'bool': 'int', 'str': 'bytes', 'ints': '(arr int)', 'strs': '(arr bytes)', 'obj': 'json', 'arr': 'json', 'json': 'json'}
    for n in order:
        fs = flat(n); r = P + n
        def oty(f, opt, t):  # option<int>/option<bytes> for a nullable or optional scalar under --options, else None
            k, _, nul = kind(n, f, t)
            if k == 'dec': return 'option<dec>' if nul or opt else None  # a decimal has no null of its own
            if not (a.options or f'{n}.{f}' in a.opt) or not (nul or opt) or k not in ('int', 'bool', 'str', 'num'): return None
            return 'option<int>' if k in ('int', 'bool') else 'option<bytes>'
        lines.append(f'(rec {r} ' + ' '.join(f'({f} {oty(f, o, t) or ty[kind(n, f, t)[0]]})' for f, o, t in fs) + ')')
        dv = []
        for f, opt, t in fs:
            k, ref, nul = kind(n, f, t)
            if oty(f, opt, t): dv.append(f'(make {oty(f, opt, t)} none)')
            elif k == 'num': dv.append('""')
            elif k == 'dec': dv.append('(dec.zero)')
            elif k in ('int', 'bool'): dv.append('(json.none)' if nul or opt else '0')
            elif k == 'str': dv.append('""')
            elif k == 'ints': dv.append('(arr 0 i 0)')
            elif k == 'strs': dv.append('(arr 0 i "")')
            elif k == 'arr': dv.append('(json.null)' if nul or opt else '(json.empty-arr)')
            elif k == 'obj' and not nul and not opt and order.index(ref) < order.index(n): dv.append(f'({P}{ref}.json ({P}{ref}.default))')
            else: dv.append('(json.null)')
        lines.append(f'(def {r}.default () {r} (new {r} ' + ' '.join(dv) + '))')
        parts = []
        for f, opt, t in fs:
            k, ref, nul = kind(n, f, t)
            v = f'(. {r} {f} r)'
            enc = {'dec': f'(json.num (dec.format {v}))', 'num': f'(if (== (len {v}) 0) (json.null) (json.num {v}))' if nul or opt else f'(json.num (if (== (len {v}) 0) "0" {v}))','int': f'(json.nint {v})' if nul or opt else f'(json.int {v})',
                   'bool': f'(json.nbool {v})' if nul or opt else f'(json.bool {v})',
                   'str': f'(json.nstr {v})' if nul or opt else f'(json.str {v})',
                   'ints': f'(json.ints {v})', 'strs': f'(json.strs {v})'}.get(k, v)
            o = oty(f, opt, t)
            if o:  # an optional string under --opt: none leaves it out, (some "") is there as null
                enc = f'(case {o} {v} (none () (json.null)) (some (x) ' + {'dec': '(json.num (dec.format x))', 'num': '(json.num x)', 'int': '(json.int x)', 'bool': '(json.bool x)', 'str': '(json.nstr x)' if opt and f'{n}.{f}' in a.opt else '(json.str x)'}[k] + '))'
            fld = f'(json.f "{f}" {enc})'
            if o and opt:
                fld = f'(if (option.is-some<{o[7:-1]}> {v}) {fld} (json.nofields))'
            elif opt:
                test = {'num': f'(== (len {v}) 0)', 'int': f'(== {v} (json.none))', 'bool': f'(== {v} (json.none))', 'str': f'(== (len {v}) 0)',
                        'ints': f'(== (len {v}) 0)', 'strs': f'(== (len {v}) 0)'}.get(k, f'(json.is-null {v})')
                fld = f'(if {test} (json.nofields) {fld})'
            parts.append(fld)
        def tree(ps):  # balanced, so building the object copies each field O(log n) times
            if not ps: return '(json.nofields)'
            if len(ps) == 1: return ps[0]
            m = len(ps) // 2
            return f'(json.f+ {tree(ps[:m])} {tree(ps[m:])})'
        lines.append(f'(def {r}.fields ((r {r})) json.fields {tree(parts)})')
        lines.append(f'(def {r}.json ((r {r})) json (json.obj ({r}.fields r)))')
        lines.append('')
    open(a.o, 'w').write('\n'.join(lines))
    print(f'tsshapes: {len(order)} shapes to {a.o}')

if __name__ == '__main__':
    main()
