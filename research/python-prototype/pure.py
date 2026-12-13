"""Pure (Python prototype): a prototype of a language + database built so that the set of affected
tests is always known exactly.

Design (each point is what buys a guarantee):
  * Pure and total: no I/O, no mutation, no recursion (iteration only over
    finite lists), every primitive is defined on all inputs. A test is a closed
    expression, so its result is a function of its code and nothing else.
  * Content-addressed definitions: a definition's identity is the hash of its
    body with bound variables numbered and references replaced by the hashes of
    what they refer to (a Merkle DAG). Names are not part of identity, and name
    resolution happens once, at load time, never at run time.
  * The database is a value: `Db` is an immutable map of relations. A
    "transaction" is a function Db -> Db. Fixtures are ordinary definitions.
  * Every call is memoised with what it depended on: the definitions that ran
    inside it, and the exact database reads it made (whole relation or
    column = value lookup), attributed to its own arguments.

Three selection levels are implemented so they can be compared:
  L1 static : a test is affected iff its Merkle hash changed.
  L2 trace  : ... iff a definition that actually executed in it changed.
  L3 memo   : re-evaluate through the memo table; only calls whose own
              dependencies or database reads changed are recomputed.
"""
import hashlib
import re

class Sym(str):
    __slots__ = ()

_TOKEN = re.compile(r'\s*(;[^\n]*|\(|\)|"(?:[^"\\]|\\.)*"|[^\s()]+)')

def parse(src):
    toks = [t for t in _TOKEN.findall(src) if not t.startswith(';')]
    pos = 0
    def rd():
        nonlocal pos
        t = toks[pos]; pos += 1
        if t == '(':
            out = []
            while toks[pos] != ')':
                out.append(rd())
            pos += 1
            return out
        if t[0] == '"': return t[1:-1]
        if t == 'true': return True
        if t == 'false': return False
        if re.fullmatch(r'-?\d+', t): return int(t)
        return Sym(t)
    forms = []
    while pos < len(toks):
        forms.append(rd())
    return forms

def unparse(x):
    if isinstance(x, list): return '(' + ' '.join(unparse(a) for a in x) + ')'
    if isinstance(x, Sym): return str(x)
    if isinstance(x, bool): return 'true' if x else 'false'
    if isinstance(x, str): return '"%s"' % x
    return str(x)

# ---------------------------------------------------------------- values

class Rec(dict):
    __slots__ = ()
    def __hash__(self): return hash(frozenset(self.items()))

class Rel:
    """An immutable relation (ordered tuple of records)."""
    __slots__ = ('rows', '_sel')
    def __init__(self, rows):
        self.rows = tuple(rows); self._sel = {}
    def select(self, col, val):
        k = (col, val)
        r = self._sel.get(k)
        if r is None:
            r = self._sel[k] = tuple(x for x in self.rows if x.get(col) == val)
        return r

class Db:
    """The database as a value: an immutable map name -> Rel."""
    __slots__ = ('tables',)
    def __init__(self, tables): self.tables = tables

_DBTOK = ('<db>',)

def _has_db(v):
    return type(v) is Db or (type(v) is tuple and any(type(x) is Db for x in v))

# ---------------------------------------------------------------- programs

def _h(obj):
    return hashlib.sha256(repr(obj).encode()).hexdigest()[:16]

_COMM = {'+', '*', '==', '!=', 'min', 'max'}

def normalize(c):
    """Semantics-preserving rewrites on canonical forms (sound because the
    language is pure and total)."""
    if type(c) is not tuple or not c or c[0] in ('v', 's', 'd', 'n'):
        return c
    c = (c[0],) + tuple(normalize(a) for a in c[1:])
    h = c[0]
    ints = [a for a in c[1:] if type(a) is int]
    if h in ('+', '-', '*') and len(c) == 3 and len(ints) == 2:
        a, b = c[1], c[2]
        return a + b if h == '+' else a - b if h == '-' else a * b
    if h == '+' and len(c) == 3:
        if c[1] == 0 and type(c[1]) is int: return c[2]
        if c[2] == 0 and type(c[2]) is int: return c[1]
    if h == '-' and len(c) == 3 and type(c[2]) is int and c[2] == 0: return c[1]
    if h == '*' and len(c) == 3:
        if type(c[1]) is int and c[1] == 1: return c[2]
        if type(c[2]) is int and c[2] == 1: return c[1]
    if h == 'if':
        if c[1] is True: return c[2]
        if c[1] is False: return c[3]
        if c[2] == c[3] and repr(c[2]) == repr(c[3]): return c[2]
        if type(c[1]) is tuple and c[1][0] == 'not': return ('if', c[1][1], c[3], c[2])
    if h == 'not' and type(c[1]) is tuple and c[1][0] == 'not': return c[1][1]
    if h in ('>', '>='):   # a > b  ==  b < a
        return ('<' if h == '>' else '<=', c[2], c[1])
    if h in _COMM and len(c) == 3:
        a, b = sorted(c[1:], key=repr)
        return (h, a, b)
    return c

class Program:
    def __init__(self, forms, normalize_hashes=False, substitute=None):
        """substitute: {name: (params, body)} bodies proven equivalent to the
        ones in `forms`, used in their place for hashing AND evaluation."""
        self.defs = {}
        self.tests = []
        for f in forms:
            if f[0] == 'def':
                self.defs[f[1]] = (f[2], f[3])
            elif f[0] == 'test':
                name = 'test:' + f[1]
                self.defs[name] = ([], f[2]); self.tests.append(name)
            else:
                raise ValueError(f[0])
        if substitute:
            self.defs.update(substitute)
        self.norm = normalize_hashes
        self.shallow = {}
        self.merkle = {}
        self._busy = set()
        for n in self.defs:
            self._merkle(n)

    def _canon(self, x, bound, depth, ref):
        t = type(x)
        if t is Sym:
            if x in bound: return ('v', bound[x])
            if x in self.defs: return ref(x)
            raise NameError(x)
        if t is str: return ('s', x)
        if t is not list: return x
        h = x[0]
        if h == 'let':
            b2 = dict(bound); b2[x[1]] = depth
            return ('let', self._canon(x[2], bound, depth, ref), self._canon(x[3], b2, depth + 1, ref))
        if h == 'fn':
            b2 = dict(bound)
            for i, p in enumerate(x[1]): b2[p] = depth + i
            return ('fn', len(x[1]), self._canon(x[2], b2, depth + len(x[1]), ref))
        head = ref(h) if h in self.defs else str(h)
        return (head,) + tuple(self._canon(a, bound, depth, ref) for a in x[1:])

    def _hash(self, name, ref):
        params, body = self.defs[name]
        c = self._canon(body, {p: i for i, p in enumerate(params)}, len(params), ref)
        if self.norm: c = normalize(c)
        return _h((len(params), c))

    def _merkle(self, name):
        if name in self.merkle: return self.merkle[name]
        if name in self._busy: raise ValueError('recursion is not allowed: ' + name)
        self._busy.add(name)
        self.shallow[name] = self._hash(name, lambda n: ('n', str(n)))
        self.merkle[name] = self._hash(name, lambda n: ('d', self._merkle(n)))
        self._busy.discard(name)
        return self.merkle[name]

    def static_deps(self, name, acc=None):
        acc = set() if acc is None else acc
        def walk(x):
            if type(x) is Sym and x in self.defs and x not in acc:
                acc.add(str(x)); self.static_deps(x, acc)
            elif type(x) is list:
                for a in x: walk(a)
        acc.add(name); walk(self.defs[name][1])
        return acc

# ---------------------------------------------------------------- evaluation

class _Frame:
    __slots__ = ('deps', 'reads', 'argrels')

class _Entry:
    __slots__ = ('merkle', 'deps', 'reads', 'result', 'prog')

_HOF = {'map', 'filter', 'fold', 'count-if', 'sum-by', 'sort-by', 'any'}

def _nth(xs, i): return xs[i] if 0 <= i < len(xs) else None

_BUILTINS = {
    '+': lambda a, b: a + b, '-': lambda a, b: a - b, '*': lambda a, b: a * b,
    'div': lambda a, b: 0 if b == 0 else a // b,
    'mod': lambda a, b: 0 if b == 0 else a % b,
    'min': min, 'max': max,
    '<': lambda a, b: a < b, '<=': lambda a, b: a <= b,
    '>': lambda a, b: a > b, '>=': lambda a, b: a >= b,
    '==': lambda a, b: a == b, '!=': lambda a, b: a != b,
    'not': lambda a: not a,
    'list': lambda *a: tuple(a), 'len': len, 'nth': _nth,
    'first': lambda xs: xs[0] if xs else None,
    'take': lambda n, xs: xs[:max(n, 0)],
    'reverse': lambda xs: xs[::-1],
    'concat': lambda a, b: a + b,
    'contains': lambda xs, x: x in xs,
    'distinct': lambda xs: tuple(dict.fromkeys(xs)),
    'sum': sum, 'sort': lambda xs: tuple(sorted(xs)),
    'range': lambda a, b: tuple(range(a, b)),
    'is-nil': lambda x: x is None,
    'rec': lambda *kv: Rec(zip(kv[0::2], kv[1::2])),
    'get': lambda r, k: r.get(k) if r is not None else None,
    'set': lambda r, k, v: Rec({**r, k: v}),
}

class Machine:
    def __init__(self, prog, base=None, use_memo=True):
        self.prog = prog
        self.use_memo = use_memo
        self.memo = {}
        self.base_memo = base.memo if base else {}
        self.base_prog = base.prog if base else None
        if base:                       # carry every earlier entry forward
            self.base_memo = {}
            for src in (base.base_memo, base.memo):
                for k, es in src.items():
                    self.base_memo.setdefault(k, []).extend(es)
        self.current = set(prog.shallow.items())
        self.trace = []                # names of bodies executed, in order
        self.stack = []
        self.steps = 0
        self.calls = 0    # bodies actually executed
        self.hits = 0

    # -- database reads are recorded against the arguments of every enclosing
    #    frame that received this relation from its caller.
    def _note(self, rel, col, val, rows):
        for f in reversed(self.stack):
            locs = f.argrels.get(id(rel))
            if not locs: break
            for (i, t) in locs:
                f.reads[(i, t, col, val)] = rows

    def _valid(self, e, name, args):
        # Code: same Merkle hash (covers renames), or every definition that
        # actually executed inside the recorded call is byte-for-byte unchanged.
        if not (e.prog is self.prog or self.prog.merkle.get(name) == e.merkle
                or e.deps <= self.current):
            return False
        for (i, t, col, val), rows in e.reads.items():
            rel = args[i].tables.get(t)
            if rel is None: return False
            cur = rel.rows if col is None else rel.select(col, val)
            if cur is not rows and cur != rows: return False
        return True

    def call(self, name, args):
        params, body = self.prog.defs[name]
        dbpos = [i for i, a in enumerate(args) if type(a) is Db]
        key = None
        if self.use_memo:
            key = (name, tuple(_DBTOK if type(a) is Db else a for a in args))
            for e in (*self.memo.get(key, ()), *self.base_memo.get(key, ())):
                if self._valid(e, name, args):
                    self.hits += 1
                    if self.stack: self.stack[-1].deps |= e.deps
                    for (i, t, col, val), rows in e.reads.items():
                        self._note(args[i].tables[t], col, val, rows)
                    return e.result
        self.calls += 1
        self.trace.append(name)
        f = _Frame(); f.deps = {(name, self.prog.shallow[name])}; f.reads = {}; f.argrels = {}
        for i in dbpos:
            for t, rel in args[i].tables.items():
                f.argrels.setdefault(id(rel), []).append((i, t))
        self.stack.append(f)
        try:
            res = self.ev(body, dict(zip(params, args)))
        finally:
            self.stack.pop()
        if self.stack: self.stack[-1].deps |= f.deps
        # A Db result derived from a Db argument is never reused: it would
        # carry over relations the call did not read.
        if self.use_memo and not (dbpos and _has_db(res)):
            e = _Entry(); e.merkle = self.prog.merkle[name]; e.deps = frozenset(f.deps)
            e.reads = f.reads; e.result = res; e.prog = self.prog
            self.memo.setdefault(key, []).append(e)
        return res

    def ev(self, x, env):
        self.steps += 1
        t = type(x)
        if t is Sym: return env[x]
        if t is not list: return x
        h = x[0]
        if h == 'if':
            return self.ev(x[2], env) if self.ev(x[1], env) else self.ev(x[3], env)
        if h == 'let':
            e2 = dict(env); e2[x[1]] = self.ev(x[2], env)
            return self.ev(x[3], e2)
        if h == 'and': return bool(self.ev(x[1], env)) and bool(self.ev(x[2], env))
        if h == 'or': return bool(self.ev(x[1], env)) or bool(self.ev(x[2], env))
        if h in _HOF: return self._hof(h, x, env)
        args = [self.ev(a, env) for a in x[1:]]
        if h in self.prog.defs: return self.call(h, args)
        b = _BUILTINS.get(h)
        if b is not None: return b(*args)
        return self._dbop(h, args)

    def _hof(self, h, x, env):
        params, body = x[1][1], x[1][2]
        ev = self.ev
        if h == 'fold':
            acc = ev(x[2], env); xs = ev(x[3], env)
            e2 = dict(env)
            for v in xs:
                e2[params[0]] = acc; e2[params[1]] = v
                acc = ev(body, e2)
            return acc
        xs = ev(x[2], env)
        e2 = dict(env); p = params[0]
        def f(v):
            e2[p] = v
            return ev(body, e2)
        if h == 'map': return tuple(f(v) for v in xs)
        if h == 'filter': return tuple(v for v in xs if f(v))
        if h == 'count-if': return sum(1 for v in xs if f(v))
        if h == 'sum-by': return sum(f(v) for v in xs)
        if h == 'any': return any(f(v) for v in xs)
        if h == 'sort-by': return tuple(sorted(xs, key=f))
        raise NameError(h)

    def _dbop(self, h, args):
        if h == 'db-new':
            return Db({args[i]: Rel(args[i + 1]) for i in range(0, len(args), 2)})
        db, t = args[0], args[1]
        rel = db.tables[t]
        if h == 'scan':
            self._note(rel, None, None, rel.rows); return rel.rows
        if h == 'lookup':
            rows = rel.select(args[2], args[3])
            self._note(rel, args[2], args[3], rows); return rows
        if h == 'insert':
            self._note(rel, None, None, rel.rows)
            tables = dict(db.tables); tables[t] = Rel(rel.rows + (args[2],))
            return Db(tables)
        raise NameError(h)

    def run_test(self, name):
        """Returns (result, steps, names of bodies executed)."""
        s0, c0 = self.steps, len(self.trace)
        try:
            r = self.call(name, [])
        except Exception as ex:            # deterministic: a result like any other
            self.stack.clear()
            r = ('error', type(ex).__name__)
        return r, self.steps - s0, self.trace[c0:]

    def run_all(self):
        return {t: self.run_test(t) for t in self.prog.tests}
