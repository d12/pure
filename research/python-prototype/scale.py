"""Overhead at size: a generated layered program (structure is synthetic, so the
selection ratios mean little; the hashing and memo-validation costs are real)."""
import json, random, time
from pure import Sym, parse, Program, Machine
rng = random.Random(3); N, T = 3000, 6000
forms = []
for i in range(N):
    lo = max(0, i - 60)
    callee = lambda: '(f%d (+ x %d))' % (rng.randrange(lo, i), rng.randrange(5)) if i > 0 and rng.random() < 0.8 else 'x'
    forms.append('(def f%d (x) (if (< (mod x %d) %d) (+ %s %d) (* %s %d)))' % (
        i, rng.randrange(2, 9), rng.randrange(1, 5), callee(), rng.randrange(9), callee(), rng.randrange(1, 4)))
src = '\n'.join(forms)
_m = Machine(Program(parse(src)), use_memo=False); picks = [(rng.randrange(N), rng.randrange(50)) for _ in range(T)]
tests = '\n'.join('(test t%d (== (f%d %d) %d))' % (j, i, x, _m.call('f%d' % i, [x])) for j, (i, x) in enumerate(picks))
F = parse(src + '\n' + tests)
t0 = time.perf_counter(); p = Program(F); t_hash = time.perf_counter() - t0
cold = Machine(p, use_memo=False); t0 = time.perf_counter(); cold.run_all(); t_cold = time.perf_counter() - t0
m = Machine(p); t0 = time.perf_counter(); m.run_all(); t_first = time.perf_counter() - t0
m2 = Machine(p, base=m); t0 = time.perf_counter(); m2.run_all(); t_noop = time.perf_counter() - t0
rows = []
for _ in range(40):
    i = rng.randrange(N); G = [list(f) for f in F]
    G[i][3] = ['+', G[i][3], 1] if False else [Sym('+'), G[i][3], 1]
    t0 = time.perf_counter(); q = Program(G); th = time.perf_counter() - t0
    c = Machine(q, use_memo=False); cr = c.run_all()
    t0 = time.perf_counter(); inc = Machine(q, base=m); ir = inc.run_all(); ti = time.perf_counter() - t0
    assert {t: v[0] for t, v in cr.items()} == {t: v[0] for t, v in ir.items()}
    rows.append(dict(static=sum(1 for t in p.tests if q.merkle[t] != p.merkle[t]), traced=sum(1 for t in p.tests if ir[t][2]),
                     changed=sum(1 for t in p.tests if cr[t][0] is not True), steps_pct=100 * inc.steps / c.steps, inc_s=ti, rehash_s=th))
avg = lambda k: sum(r[k] for r in rows) / len(rows)
out = dict(definitions=N, tests=T, hash_all_s=t_hash, cold_run_s=t_cold, first_memo_run_s=t_first, nothing_changed_run_s=t_noop,
           one_edit=dict(mean_tests_static=avg('static'), mean_tests_traced=avg('traced'), mean_tests_changed=avg('changed'),
                         mean_steps_pct_of_cold=avg('steps_pct'), mean_incremental_s=avg('inc_s'), mean_full_rehash_s=avg('rehash_s')))
json.dump(out, open('scale_results.json', 'w'), indent=1); print(json.dumps(out, indent=1))
