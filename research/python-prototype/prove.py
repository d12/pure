"""Equivalence proofs for Pure definitions with Z3.

Covers the scalar fragment: integers, booleans, strings, records read through
`get` (as uninterpreted fields), conditionals, lets, and calls to other
definitions in the fragment (inlined). Lists and database operations are out of
the fragment and reported as such.

A proof means: for ALL arguments, old and new return the same value."""
import z3
from pure import Sym

_V = z3.Datatype('Val')
_V.declare('I', ('i', z3.IntSort())); _V.declare('B', ('b', z3.BoolSort()))
_V.declare('S', ('s', z3.StringSort())); _V.declare('Nil'); _V.declare('Opaque', ('o', z3.IntSort()))
Val = _V.create()

class NotInFragment(Exception): pass

def _val(k, e):
    return e if k == 'val' else Val.I(e) if k == 'int' else Val.B(e) if k == 'bool' else Val.S(e)
def _int(k, e):
    if k == 'int': return e
    if k == 'val': return Val.i(e)
    raise NotInFragment('int expected')
def _bool(k, e):
    if k == 'bool': return e
    if k == 'val': return Val.b(e)
    raise NotInFragment('bool expected')

def _fdiv(a, b):   # Pure `div`: floor division, 0 when dividing by zero
    return z3.If(b == 0, 0, z3.If(b > 0, a / b, (-a) / (-b)))

_getters = {}
def _getter(k):
    if k not in _getters: _getters[k] = z3.Function('get_' + k, Val, Val)
    return _getters[k]

def tr(prog, x, env, depth=0):
    t = type(x)
    if t is Sym: return env[x]
    if t is bool: return ('bool', z3.BoolVal(x))
    if t is int: return ('int', z3.IntVal(x))
    if t is str: return ('str', z3.StringVal(x))
    h = x[0]
    T = lambda a: tr(prog, a, env, depth)
    if h == 'let':
        e2 = dict(env); e2[x[1]] = T(x[2]); return tr(prog, x[3], e2, depth)
    if h == 'if':
        c = _bool(*T(x[1])); a = T(x[2]); b = T(x[3])
        if a[0] == b[0]: return (a[0], z3.If(c, a[1], b[1]))
        return ('val', z3.If(c, _val(*a), _val(*b)))
    if h in ('and', 'or'):
        f = z3.And if h == 'and' else z3.Or
        return ('bool', f(_bool(*T(x[1])), _bool(*T(x[2]))))
    if h == 'not': return ('bool', z3.Not(_bool(*T(x[1]))))
    if h in ('+', '-', '*', 'div', 'mod', 'min', 'max', '<', '<=', '>', '>='):
        a = _int(*T(x[1])); b = _int(*T(x[2]))
        if h == '+': return ('int', a + b)
        if h == '-': return ('int', a - b)
        if h == '*': return ('int', a * b)
        if h == 'div': return ('int', _fdiv(a, b))
        if h == 'mod': return ('int', z3.If(b == 0, 0, a - b * _fdiv(a, b)))
        if h == 'min': return ('int', z3.If(a <= b, a, b))
        if h == 'max': return ('int', z3.If(a >= b, a, b))
        return ('bool', {'<': a < b, '<=': a <= b, '>': a > b, '>=': a >= b}[h])
    if h in ('==', '!='):
        a = T(x[1]); b = T(x[2])
        eq = (a[1] == b[1]) if a[0] == b[0] else (_val(*a) == _val(*b))
        return ('bool', eq if h == '==' else z3.Not(eq))
    if h == 'get' and type(x[2]) is str:
        return ('val', _getter(x[2])(_val(*T(x[1]))))
    if h == 'is-nil':
        a = T(x[1])
        return ('bool', Val.is_Nil(a[1]) if a[0] == 'val' else z3.BoolVal(False))
    if h in prog.defs:
        if depth > 20: raise NotInFragment('depth')
        params, body = prog.defs[h]
        return tr(prog, body, dict(zip(params, [T(a) for a in x[1:]])), depth + 1)
    raise NotInFragment(str(h))

def prove_equiv(old, new, name, timeout_ms=5000):
    """-> ('proved', None) | ('refuted', {param: value}) | ('unknown', why) | ('outside', why)"""
    po, bo = old.defs[name]; pn, bn = new.defs[name]
    if len(po) != len(pn): return ('refuted', 'arity')
    consts = [z3.Const('p%d' % i, Val) for i in range(len(po))]
    try:
        a = tr(old, bo, {p: ('val', c) for p, c in zip(po, consts)})
        b = tr(new, bn, {p: ('val', c) for p, c in zip(pn, consts)})
    except NotInFragment as ex:
        return ('outside', str(ex))
    s = z3.Solver(); s.set('timeout', timeout_ms)
    s.add(_val(*a) != _val(*b))
    r = s.check()
    if r == z3.unsat: return ('proved', None)
    if r == z3.unknown: return ('unknown', s.reason_unknown())
    m = s.model(); cex = {}
    for p, c in zip(po, consts):
        v = m.eval(c, model_completion=True)
        d = v.decl().name()
        cex[str(p)] = (v.arg(0).as_long() if d == 'I' else z3.is_true(v.arg(0)) if d == 'B'
                       else v.arg(0).as_string() if d == 'S' else None if d == 'Nil' else '<opaque>')
    return ('refuted', cex)


def _smallest_change(a, b):
    """The smallest pair of differing subterms, when the edit is confined to one."""
    if isinstance(a, list) and isinstance(b, list) and len(a) == len(b):
        diff = [i for i in range(len(a)) if a[i] != b[i] or type(a[i]) is not type(b[i])]
        if len(diff) == 1 and diff[0] != 0:   # binders are fine: free variables are quantified over
            return _smallest_change(a[diff[0]], b[diff[0]])
    return a, b

def _free(x, prog, acc):
    if type(x) is Sym:
        if x not in prog.defs: acc.add(x)
    elif isinstance(x, list):
        for a in x[1:] if x and type(x[0]) is Sym else x: _free(a, prog, acc)
    return acc

def prove_change(old, new, name, timeout_ms=5000):
    """Whole-definition proof, or, when the definition is outside the fragment,
    a proof that the one subterm that changed is equal for every value of its
    free variables (which implies the definitions are equal, by congruence)."""
    v = prove_equiv(old, new, name, timeout_ms)
    if v[0] != 'outside': return v
    a, b = _smallest_change(old.defs[name][1], new.defs[name][1])
    names = sorted(_free(a, old, set()) | _free(b, new, set()))
    env = {n: ('val', z3.Const('fv_' + n, Val)) for n in names}
    try:
        ta = tr(old, a, env); tb = tr(new, b, env)
    except (NotInFragment, KeyError) as ex:
        return ('outside', str(ex))
    s = z3.Solver(); s.set('timeout', timeout_ms)
    s.add(_val(*ta) != _val(*tb))
    r = s.check()
    return ('proved', 'subterm') if r == z3.unsat else ('unknown', 'subterm not proved')
