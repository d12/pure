"""Question 2 in an existing dynamic language (Python).

Selector A, "line trace": a test is affected iff a line it executed changed.
  This is what per-test coverage tools do.
Selector B, "sound trace": a test is affected iff
  - the body of a function it executed changed, or
  - the load-time part of any module it had loaded changed (everything outside
    function bodies: constants, class shapes, defaults, decorators, registries), or
  - a file it opened changed.
Ground truth: run every test before and after each change and compare results.
"""
import ast, hashlib, json, os, subprocess, sys, tempfile, textwrap

APP = {
 'app/__init__.py': '',
 'app/pricing.py': '''
    RATE = 13
    def tax(amount):
        return amount * RATE // 100
    def total(amount, shipping=5):
        return amount + tax(amount) + shipping
    ''',
 'app/models.py': '''
    class Climb:
        def __init__(self, grade): self.grade = grade
        def points(self): return (self.grade + 1) * 100
    class CompClimb(Climb):
        pass
    ''',
 'app/hooks.py': '''
    HOOKS = []
    def on_send(fn):
        HOOKS.append(fn); return fn
    @on_send
    def award(points): return points
    def run(points):
        for h in HOOKS: points = h(points)
        return points
    ''',
 'app/config.py': '''
    import os
    def bonus():
        with open(os.path.join(os.path.dirname(__file__), 'bonus.txt')) as f:
            return int(f.read())
    ''',
 'app/bonus.txt': '50',
 'tests.py': '''
    from app import pricing, models, hooks, config
    def test_tax(): return pricing.tax(100)
    def test_total(): return pricing.total(100)
    def test_points(): return models.Climb(3).points()
    def test_comp_points(): return models.CompClimb(3).points()
    def test_hooks(): return hooks.run(10)
    def test_bonus(): return config.bonus()
    ''',
}
CHANGES = [  # (label, file, old, new)
 ('edit an executed line', 'app/models.py', '(self.grade + 1) * 100', '(self.grade + 2) * 100'),
 ('edit a module constant', 'app/pricing.py', 'RATE = 13', 'RATE = 15'),
 ('edit a default argument', 'app/pricing.py', 'shipping=5', 'shipping=7'),
 ('add a method override', 'app/models.py', '    pass', '    def points(self): return 999'),
 ('register a new hook', 'app/hooks.py', 'def run(points):', '@on_send\ndef double(points): return points * 2\ndef run(points):'),
 ('edit a data file', 'app/bonus.txt', '50', '75'),
 ('no-op edit of an executed function', 'app/pricing.py', 'return amount + tax(amount) + shipping', 'return amount + tax(amount) + shipping + 0'),
]
RUNNER = '''
import ast, hashlib, json, os, sys
root = os.getcwd(); sys.path.insert(0, root)
opened = set()
sys.addaudithook(lambda ev, a: opened.add(os.path.abspath(a[0])) if ev == "open" and isinstance(a[0], str) and os.path.abspath(a[0]).startswith(root) and not a[0].endswith((".py", ".pyc")) else None)
import tests
out = {}
for name in sorted(n for n in dir(tests) if n.startswith("test_")):
    lines, funcs = set(), set(); opened.clear()
    def tracer(frame, event, arg):
        f = frame.f_code.co_filename
        if not f.startswith(root): return None
        rel = os.path.relpath(f, root)
        if event == "call": funcs.add((rel, frame.f_code.co_qualname))
        if event == "line": lines.add((rel, frame.f_lineno))
        return tracer
    sys.settrace(tracer)
    try: res = repr(getattr(tests, name)())
    except Exception as ex: res = "raised " + type(ex).__name__
    sys.settrace(None)
    mods = sorted(os.path.relpath(m.__file__, root) for m in sys.modules.values() if getattr(m, "__file__", None) and m.__file__.startswith(root))
    out[name] = dict(result=res, lines=sorted(lines), funcs=sorted(funcs), files=sorted(os.path.relpath(p, root) for p in opened), modules=mods)
print(json.dumps(out))
'''
def h(s): return hashlib.sha256(s.encode()).hexdigest()[:12]

def analyse(root):
    """-> ({(file, qualname): body hash}, {file: load-time hash}, {file: content hash})"""
    funcs, shells, files = {}, {}, {}
    for dp, _, fns in os.walk(root):
        for fn in fns:
            p = os.path.join(dp, fn); rel = os.path.relpath(p, root); src = open(p).read()
            files[rel] = h(src)
            if not fn.endswith('.py'): continue
            tree = ast.parse(src)
            def visit(node, prefix):
                for ch in ast.iter_child_nodes(node):
                    if isinstance(ch, (ast.FunctionDef, ast.AsyncFunctionDef)):
                        q = prefix + ch.name
                        funcs[(rel, q)] = h(ast.dump(ast.Module(body=ch.body, type_ignores=[])))
                        visit(ch, q + '.<locals>.')
                        ch.body = [ast.Pass()]
                    elif isinstance(ch, ast.ClassDef): visit(ch, prefix + ch.name + '.')
                    else: visit(ch, prefix)
            visit(tree, '')
            shells[rel] = h(ast.dump(tree))
    return funcs, shells, files

def materialise(root, files):
    for rel, src in files.items():
        p = os.path.join(root, rel); os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'w').write(textwrap.dedent(src).lstrip('\n') if rel.endswith('.py') else src)
    open(os.path.join(root, 'runner.py'), 'w').write(RUNNER)

def run(root):
    return json.loads(subprocess.run([sys.executable, '-B', 'runner.py'], cwd=root, capture_output=True, text=True, check=True).stdout)

rows = []
with tempfile.TemporaryDirectory() as d0:
    materialise(d0, APP); base = run(d0); bf, bs, bfiles = analyse(d0)
    for label, file, old, new in CHANGES:
        with tempfile.TemporaryDirectory() as d1:
            materialise(d1, APP)
            p = os.path.join(d1, file); src = open(p).read(); assert old in src, label
            open(p, 'w').write(src.replace(old, new))
            after = run(d1); nf, ns, nfiles = analyse(d1)
            old_lines = open(os.path.join(d0, file)).read().split('\n'); new_lines = open(p).read().split('\n')
            changed_lines = {(file, i + 1) for i, l in enumerate(old_lines) if i >= len(new_lines) or new_lines[i] != l}
            truth = sorted(t for t in base if base[t]['result'] != after[t]['result'])
            A = sorted(t for t in base if changed_lines & {tuple(x) for x in base[t]['lines']})
            B = sorted(t for t in base if
                       any(nf.get(tuple(f)) != bf.get(tuple(f)) for f in base[t]['funcs'])
                       or any(ns.get(m) != bs.get(m) for m in base[t]['modules'])
                       or any(nfiles.get(f) != bfiles.get(f) for f in base[t]['files']))
            rows.append(dict(change=label, truth=truth, line_trace=A, line_trace_missed=sorted(set(truth) - set(A)),
                             sound_trace=B, sound_trace_missed=sorted(set(truth) - set(B)), sound_trace_extra=len(set(B) - set(truth))))
json.dump(rows, open('pytrace_results.json', 'w'), indent=1)
for r in rows:
    print('%-28s truth=%d  line-trace: selected %d, MISSED %d   sound-trace: selected %d, missed %d, extra %d' % (
        r['change'], len(r['truth']), len(r['line_trace']), len(r['line_trace_missed']),
        len(r['sound_trace']), len(r['sound_trace_missed']), r['sound_trace_extra']))
