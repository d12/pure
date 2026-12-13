"""Measure test selection against ground truth on the Pure sample app.

For every single-site mutation of every definition:
  truth = tests whose result differs in a cold, memo-free run
  L1    = tests whose Merkle hash changed            (static closure)
  L2    = tests in which a changed definition executed (dynamic trace)
  L3    = memoised re-evaluation; checked equal to the cold run
"""
import copy, json, random, sys, time
from pure import Sym, parse, Program, Machine
from prove import prove_equiv, prove_change

SRC = open('app.pure').read()
FORMS = parse(SRC)
REL = {'<': '<=', '<=': '<', '>': '>=', '>=': '>', '==': '!=', '!=': '=='}
AR = {'+': '-', '-': '+', '*': '+'}
BOOL = {'and': 'or', 'or': 'and'}
FIXTURES = {'seed'}

def sites(x, path=()):
    yield path, x
    if isinstance(x, list):
        for i, a in enumerate(x):
            yield from sites(a, path + (i,))

def put(x, path, new):
    if not path: return new
    x = list(x); x[path[0]] = put(x[path[0]], path[1:], new); return x

def mutations(body):
    for path, n in sites(body):
        if isinstance(n, list) and n and isinstance(n[0], Sym):
            h = str(n[0])
            for table in (REL, AR, BOOL):
                if h in table: yield path, [Sym(table[h])] + n[1:]
            if h == 'if': yield path, [n[0], n[1], n[3], n[2]]
        elif type(n) is bool: yield path, (not n)
        elif type(n) is int: yield path, n + 1
        elif type(n) is str: yield path, n + 'x'

def with_body(forms, name, body):
    return [[f[0], f[1], f[2], body] if (f[0] == 'def' and f[1] == name) else f for f in forms]

def results(run): return {t: v[0] for t, v in run.items()}

base_prog = Program(FORMS)
base = Machine(base_prog)
base_run = base.run_all()
base_res = results(base_run)
assert all(v is True for v in base_res.values())
cold0 = Machine(base_prog, use_memo=False); cold0_run = cold0.run_all()
TESTS = base_prog.tests
base_deps = {t: {n for n, _ in base.memo[(t, ())][0].deps} for t in TESTS}
static = {t: base_prog.static_deps(t) for t in TESTS}
out = {'app': {
    'definitions': len(base_prog.defs) - len(TESTS), 'tests': len(TESTS),
    'cold_steps': cold0.steps, 'warm_first_run_steps': base.steps,
    'mean_static_deps': sum(len(s) - 1 for s in static.values()) / len(TESTS),
    'mean_executed_deps': sum(len(s) - 1 for s in base_deps.values()) / len(TESTS)}}

# ---- expression-level trace: which syntax nodes did each test evaluate?
def box(x):
    if isinstance(x, list):
        if x and x[0] == 'fn': return [x[0], x[1], box(x[2])]
        if x and x[0] == 'let': return [x[0], x[1], box(x[2]), box(x[3])]
        return [x[0]] + [box(a) for a in x[1:]] if x and isinstance(x[0], Sym) else [box(a) for a in x]
    return x if isinstance(x, Sym) else [Sym('lit'), x]
class Tracing(Machine):
    def ev(self, x, env):
        if type(x) is list:
            self.cover.add(id(x))
            if x[0] == 'lit': self.steps += 1; return x[1]
        return Machine.ev(self, x, env)
BOXED = [[f[0], f[1], f[2], box(f[3])] if f[0] == 'def' else [f[0], f[1], box(f[2])] for f in FORMS]
def node_at(x, path):
    for i in path: x = x[i]
    return x
tm = Tracing(Program(BOXED), use_memo=False); COVER = {}
for t in TESTS:
    tm.cover = set(); tm.run_test(t); COVER[t] = tm.cover
BOXED_BODY = {f[1]: f[3] for f in BOXED if f[0] == 'def'}
def site_tests(name, path):
    nid = id(node_at(BOXED_BODY[name], path))
    return {t for t in TESTS if nid in COVER[t]}

def evaluate(forms, site=None):
    """-> dict of per-change measurements; raises if incremental != cold."""
    prog = Program(forms)
    cold = Machine(prog, use_memo=False); t0 = time.perf_counter(); cr = cold.run_all(); tc = time.perf_counter() - t0
    inc = Machine(prog, base=base); t0 = time.perf_counter(); ir = inc.run_all(); ti = time.perf_counter() - t0
    assert results(cr) == results(ir), 'incremental result differs from cold run'
    changed = {n for n, h in base_prog.shallow.items() if prog.shallow.get(n) != h}
    truth = {t for t in TESTS if results(cr)[t] != base_res[t]}
    l1 = {t for t in TESTS if prog.merkle[t] != base_prog.merkle[t]}
    l2 = {t for t in l1 if base_deps[t] & changed}
    # "real work": a body other than the test expression and the fixture ran
    l3 = {t for t in TESTS if any(n != t and n not in FIXTURES for n in ir[t][2])}
    assert truth <= l1 and truth <= l2 and truth <= l3, 'MISSED TEST'
    assert {t for t in TESTS if ir[t][2]} == l2
    lx = site_tests(*site) if site else l2
    assert truth <= lx <= l2, 'expression trace missed a test'
    return dict(truth=len(truth), l1=len(l1), l2=len(l2), lx=len(lx), exact_lx=(lx == truth), l3=len(l3), cold_steps=cold.steps,
                inc_steps=inc.steps, cold_s=tc, inc_s=ti, exact_l2=(l2 == truth), exact_l3=(l3 == truth))

def summarise(rows):
    n = len(rows); s = lambda k: sum(r[k] for r in rows)
    return dict(changes=n, killed=sum(1 for r in rows if r['truth']),
                mean_truth=s('truth') / n, mean_l1=s('l1') / n, mean_l2=s('l2') / n, mean_lx=s('lx') / n, exact_lx_pct=100 * s('exact_lx') / n, mean_l3=s('l3') / n,
                exact_l2_pct=100 * s('exact_l2') / n, exact_l3_pct=100 * s('exact_l3') / n,
                steps_pct_of_cold=100 * s('inc_steps') / s('cold_steps'),
                wall_pct_of_cold=100 * s('inc_s') / s('cold_s'))

# ---- 1. every single-site mutation
rows = {'logic': [], 'fixture': []}
for f in FORMS:
    if f[0] != 'def': continue
    for path, new in mutations(f[3]):
        r = evaluate(with_body(FORMS, f[1], put(f[3], path, new)), site=(f[1], path))
        rows['fixture' if f[1] in FIXTURES else 'logic'].append(r)
out['mutations'] = {k: summarise(v) for k, v in rows.items()}
out['mutations']['all'] = summarise(rows['logic'] + rows['fixture'])

# ---- 2. several edits at once, and a long chain of edits carrying the memo forward
rng = random.Random(7)
allm = [(f[1], path, new) for f in FORMS if f[0] == 'def' for path, new in mutations(f[3])]
multi = []
for _ in range(300):
    forms = FORMS
    for name, path, new in rng.sample(allm, rng.choice([2, 3, 4])):
        body = next(f[3] for f in forms if f[0] == 'def' and f[1] == name)
        try: forms = with_body(forms, name, put(body, path, new))
        except Exception: pass
    multi.append(evaluate(forms))
out['multi_edit'] = summarise(multi)

live = {}; mach = base; steps_inc = steps_cold = 0; chain_n = 400
for _ in range(chain_n):
    name, path, new = rng.choice(allm)
    if name in live and rng.random() < 0.5: del live[name]       # revert an earlier edit
    else: live[name] = (path, new)
    forms = FORMS
    for nm, (p, nw) in live.items():
        body = next(f[3] for f in FORMS if f[0] == 'def' and f[1] == nm)
        forms = with_body(forms, nm, put(body, p, nw))
    prog = Program(forms)
    cold = Machine(prog, use_memo=False); cr = cold.run_all()
    mach = Machine(prog, base=mach); ir = mach.run_all()
    assert results(cr) == results(ir), 'chain: incremental differs from cold'
    steps_inc += mach.steps; steps_cold += cold.steps
out['edit_chain'] = dict(edits=chain_n, steps_pct_of_cold=100 * steps_inc / steps_cold,
                         memo_entries=sum(len(v) for v in mach.base_memo.values()) + sum(len(v) for v in mach.memo.values()))

# ---- 3. behaviour-preserving refactors: how many tests does each hashing scheme invalidate?
def binders(x, acc):
    if isinstance(x, list) and x:
        if x[0] == 'let': acc.add(x[1])
        if x[0] == 'fn': acc.update(x[1])
        for a in x: binders(a, acc)
    return acc
def rename(x, m):
    if isinstance(x, list): return [rename(a, m) for a in x]
    return m.get(x, x) if isinstance(x, Sym) else x

def refactors():
    for f in FORMS:
        if f[0] != 'def': continue
        name, params, body = f[1], f[2], f[3]
        m = {b: Sym(b + '_r') for b in binders(body, set(params))}
        yield 'rename variables', [[g[0], g[1], rename(g[2], m), rename(g[3], m)] if g is f else g for g in FORMS]
        mm = {Sym(name): Sym(name + '-v2')}
        yield 'rename definition', [[g[0], mm.get(g[1], g[1]), g[2], rename(g[3], mm)] if g[0] == 'def'
                                    else [g[0], g[1], rename(g[2], mm)] for g in FORMS]
        for path, n in sites(body):
            if not (isinstance(n, list) and n and isinstance(n[0], Sym)): continue
            h = str(n[0]); R = lambda kind, new: (kind, with_body(FORMS, name, put(body, path, new)))
            if h in ('+', '*', '==', '!='): yield R('swap commutative operands', [n[0], n[2], n[1]])
            if h in ('+', '-', '*'): yield R('add zero', [Sym('+'), n, 0])
            if h in ('<', '<=', '>', '>='):
                yield R('flip comparison', [Sym({'<': '>', '<=': '>=', '>': '<', '>=': '<='}[h]), n[2], n[1]])
                yield R('negate comparison', [Sym('not'), [Sym({'<': '>=', '<=': '>', '>': '<=', '>=': '<'}[h]), n[1], n[2]]])
            if h == 'if': yield R('invert condition', [n[0], [Sym('not'), n[1]], n[3], n[2]])
            if h == 'and': yield R('De Morgan', [Sym('not'), [Sym('or'), [Sym('not'), n[1]], [Sym('not'), n[2]]]])
            if h == 'or': yield R('De Morgan', [Sym('not'), [Sym('and'), [Sym('not'), n[1]], [Sym('not'), n[2]]]])
    forms = list(FORMS); random.Random(1).shuffle(forms)
    yield 'reorder definitions', forms
    yield 'add unused definition', FORMS + parse('(def unused-helper (x) (+ x 41))')

ref = {}
for kind, forms in refactors():
    plain = Program(forms)
    tests = [t for t in plain.tests]
    cold = Machine(plain, use_memo=False)
    assert results(cold.run_all()) == base_res, 'refactor changed behaviour: ' + kind
    norm_base = Program(FORMS, normalize_hashes=True); norm = Program(forms, normalize_hashes=True)
    changed = [n for n in base_prog.defs if n in plain.defs and plain.merkle[n] != base_prog.merkle[n]
               and plain.shallow[n] != base_prog.shallow[n]]
    proved = {}
    for n in changed:
        if prove_change(base_prog, plain, n)[0] == 'proved': proved[n] = base_prog.defs[n]
    smt = Program(forms, substitute=proved)
    inc = Machine(plain, base=base); inc.run_all()
    d = ref.setdefault(kind, dict(n=0, plain=0, normalised=0, proved=0, either=0, inc_steps=0, cold_steps=0))
    d['n'] += 1
    d['plain'] += sum(1 for t in TESTS if plain.merkle[t] != base_prog.merkle[t])
    d['normalised'] += sum(1 for t in TESTS if norm.merkle[t] != norm_base.merkle[t])
    d['proved'] += sum(1 for t in TESTS if smt.merkle[t] != base_prog.merkle[t])
    d['either'] += sum(1 for t in TESTS if smt.merkle[t] != base_prog.merkle[t] and norm.merkle[t] != norm_base.merkle[t])
    d['inc_steps'] += inc.steps; d['cold_steps'] += cold.steps
out['refactors'] = {k: dict(refactors=d['n'], tests_rerun_plain_hash=d['plain'] / d['n'],
                            tests_rerun_normalised_hash=d['normalised'] / d['n'],
                            tests_rerun_after_proof=d['proved'] / d['n'], tests_rerun_both=d['either'] / d['n'],
                            memo_steps_pct_of_cold=100 * d['inc_steps'] / d['cold_steps']) for k, d in ref.items()}

# ---- 4. hand-written rewrites: proof verdict vs what the tests can see
hand = [('base-points', '(+ (* grade 100) 100)'), ('clamp', '(min hi (max lo x))'),
        ('discount', '(div (* price (- 100 (clamp pct 0 100))) 100)'),
        ('with-tax', '(div (* amount (+ 100 (tax-rate country))) 100)'),
        ('send-points', '(+ (base-points grade) (if (is-flash attempts) 50 (- 0 (attempt-penalty attempts))))'),
        ('font-band', '(if (>= g 10) 8 (if (>= g 6) 7 (if (>= g 3) 6 5)))'),
        ('trial-active', '(>= days 1)'), ('grade-valid', '(not (or (< g 0) (> g 17)))'),
        ('plan-price', '(if (== plan "standard") 4900 (if (== plan "pro") 9900 0))'),
        ('is-listed', '(not (or (not (get climb "active")) (== (get climb "kind") "draft")))'),
        ('attempt-penalty', '(min 50 (* (max (- attempts 1) 0) 10))'),
        ('active-climbs', '(filter (fn (c) (and (get c "active") (!= (get c "kind") "draft"))) (gym-climbs db gym-id))')]
out['hand_rewrites'] = []
for name, body in hand:
    forms = with_body(FORMS, name, parse(body)[0]); prog = Program(forms)
    verdict, detail = prove_change(base_prog, prog, name)
    confirmed = None
    if verdict == 'refuted' and isinstance(detail, dict) and '<opaque>' not in detail.values():
        args = [detail[p] for p in base_prog.defs[name][0]]
        a = Machine(base_prog, use_memo=False).call(name, list(args)); b = Machine(prog, use_memo=False).call(name, list(args))
        confirmed = dict(args=args, old=a, new=b, differs=(a != b))
    r = evaluate(forms)
    out['hand_rewrites'].append(dict(definition=name, rewrite=body, verdict=verdict, counterexample=confirmed,
                                     tests_changed=r['truth'], tests_selected_l2=r['l2']))

json.dump(out, open('results.json', 'w'), indent=1, default=str)
print(json.dumps(out, indent=1, default=str))
