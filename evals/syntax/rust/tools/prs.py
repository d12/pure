#!/usr/bin/env python3
"""EXPERIMENT: translate Pure's Rust-like surface (.pr) to Pure (.pure), keeping every line on its line.
  prs.py IN.pr OUT.pure      exit 1 with 'IN.pr:LINE: message' on a syntax error"""
import re, sys

KW = {"fn", "struct", "enum", "test", "prove", "let", "if", "else", "match", "for", "in", "fold", "while", "true", "false"}
TOK = re.compile(r'\s+|//[^\n]*|"(?:\\.|[^"\\])*"|0x[0-9a-fA-F]+|\d+\.\d+|\d+|[A-Za-z_][A-Za-z0-9_]*|::|->|=>|\.\.|==|!=|<=|>=|&&|\|\||<<|>>|[-+*/%<>=!&|^(){}\[\],;:.]')

class Err(Exception): pass

def lex(src):
    out, pos, line = [], 0, 1
    while pos < len(src):
        m = TOK.match(src, pos)
        if not m: raise Err(f"{line}: unexpected character {src[pos]!r}")
        t = m.group(0)
        if not t.isspace() and not t.startswith("//"): out.append((t, line))
        line += t.count("\n"); pos = m.end()
    out.append(("<eof>", line)); return out

def name(t):  # surface identifier -> Pure name: inner _ is -, a leading _ stays
    lead = len(t) - len(t.lstrip("_")); return t[:lead] + t[lead:].replace("_", "-")

class A:  # atom
    def __init__(s, t, l): s.t, s.l0, s.l1 = t, l, l
class L:  # list
    def __init__(s, kids, l0, l1): s.kids, s.l0, s.l1 = kids, l0, l1

class P:
    def __init__(s, toks): s.t, s.i, s.scopes, s.gen = toks, 0, [], 0
    def peek(s, k=0): return s.t[s.i + k][0]
    def line(s, k=0): return s.t[min(s.i + k, len(s.t) - 1)][1]
    def next(s): x = s.t[s.i]; s.i += 1; return x
    def eat(s, t):
        if s.peek() == t: return s.next()
        raise Err(f"{s.line()}: expected {t!r}, found {s.peek()!r}")
    def ident(s):
        t, l = s.next()
        if not re.match(r"[A-Za-z_]", t) or t in KW: raise Err(f"{l}: expected a name, found {t!r}")
        return t, l
    def local(s, t): return any(t in sc for sc in s.scopes)
    def fresh(s): s.gen += 1; return f"ix{s.gen}"

    # ---- items
    def items(s):
        out = []
        while s.peek() != "<eof>":
            k = s.peek()
            if k == "fn": out.append(s.fn())
            elif k == "struct": out.append(s.struct())
            elif k == "enum": out.append(s.enum())
            elif k == "test": out.append(s.test())
            elif k == "prove": out.append(s.prove())
            else: raise Err(f"{s.line()}: expected fn, struct, enum, test or prove at the top level, found {k!r}")
        return out
    def ty(s):
        l = s.line()
        if s.peek() == "[":
            s.next(); t = s.ty(); r = s.eat("]")[1]; return L([A("arr", l), t], l, r)
        t, l = s.ident(); n = ".".join([name(t)] + [name(s.next() and s.ident()[0]) for _ in iter(lambda: s.peek() == ".", False)])
        if s.peek() == "<":
            s.next(); args = [s.ty()]
            while s.peek() == ",": s.next(); args.append(s.ty())
            s.eat(">"); n += "<" + " ".join(tyflat(a) for a in args) + ">"
        return A(n, l)
    def dotted(s):
        t, l = s.ident(); parts = [name(t)]
        while s.peek() == ".": s.next(); parts.append(name(s.ident()[0]))
        return ".".join(parts), l
    def params(s):
        s.eat("("); ps = []; names = set()
        while s.peek() != ")":
            t, l = s.ident(); names.add(t)
            if s.peek() == ":": s.next(); ps.append(L([A(name(t), l), s.ty()], l, s.line(-1)))
            else: ps.append(A(name(t), l))
            if s.peek() != ")": s.eat(",")
        s.eat(")"); return ps, names
    def fn(s):
        l0 = s.eat("fn")[1]; n, _ = s.dotted(); gens = []
        if s.peek() == "<":
            s.next()
            while s.peek() != ">":
                gens.append(A(s.ident()[0], s.line(-1)))
                if s.peek() != ">": s.eat(",")
            s.eat(">")
        ps, names = s.params(); rt = None
        if s.peek() == "->": s.next(); rt = s.ty()
        s.scopes.append(names); body = s.block(); s.scopes.pop()
        d = L([A("def", l0), A(n, l0), L(ps, l0, l0)] + ([rt] if rt else []) + [body], l0, body.l1)
        return L([A("generic", l0), L(gens, l0, l0), d], l0, body.l1) if gens else d
    def fields(s, close):
        fs = []
        while s.peek() != close:
            t, l = s.ident(); s.eat(":"); fs.append(L([A(name(t), l), s.ty()], l, s.line(-1)))
            if s.peek() != close: s.eat(",")
        return fs
    def struct(s):
        l0 = s.eat("struct")[1]; n, _ = s.dotted(); s.eat("{"); fs = s.fields("}"); l1 = s.eat("}")[1]
        return L([A("rec", l0), A(n, l0)] + fs, l0, l1)
    def enum(s):
        l0 = s.eat("enum")[1]; n, _ = s.dotted(); s.eat("{"); vs = []
        while s.peek() != "}":
            t, l = s.ident(); fs = []
            if s.peek() == "(": s.next(); fs = s.fields(")"); s.eat(")")
            vs.append(L([A(name(t), l)] + fs, l, s.line(-1)))
            if s.peek() != "}": s.eat(",")
        l1 = s.eat("}")[1]; return L([A("sum", l0), A(n, l0)] + vs, l0, l1)
    def test(s):
        l0 = s.eat("test")[1]; n, _ = s.dotted(); s.scopes.append(set()); b = s.block(); s.scopes.pop()
        return L([A("test", l0), A(n, l0), b], l0, b.l1)
    def prove(s):
        l0 = s.eat("prove")[1]; n, _ = s.dotted(); ps, names = s.params(); s.scopes.append(names); b = s.block(); s.scopes.pop()
        return L([A("prove", l0), A(n, l0), L(ps, l0, l0), b], l0, b.l1)

    # ---- expressions
    def block(s):
        l0 = s.eat("{")[1]; binds = []; s.scopes.append(set())
        while s.peek() == "let":
            lt = s.next()[1]; t, l = s.ident()
            if s.peek() == ":": s.next(); s.ty()  # annotation: documentation only
            s.eat("="); v = s.expr(); s.eat(";"); s.scopes[-1].add(t); binds += [A(name(t), l), v]
        if s.peek() == "}": raise Err(f"{s.line()}: a block ends in an expression (its value)")
        e = s.expr()
        if s.peek() == ";": raise Err(f"{s.line()}: no ; after a block's last expression (it is the value)")
        l1 = s.eat("}")[1]; s.scopes.pop()
        if not binds: return e
        return L([A("let" if len(binds) == 2 else "lets", l0)] + binds + [e], l0, l1)
    BIN = [("||",), ("&&",), ("==", "!=", "<", ">", "<=", ">="), ("|",), ("^",), ("&",), ("<<", ">>"), ("+", "-"), ("*", "/", "%")]
    OPS = {"||": "or", "&&": "and", "|": "bor", "^": "bxor", "&": "band", "<<": "shl", ">>": "shr"}
    NARY = {"||", "&&", "|", "^", "&", "+", "*"}
    def expr(s, lvl=0, nostruct=False):
        if lvl == len(s.BIN): return s.unary(nostruct)
        e = s.expr(lvl + 1, nostruct)
        while s.peek() in s.BIN[lvl]:
            op, l = s.next(); r = s.expr(lvl + 1, nostruct)
            if lvl == 2 and s.peek() in s.BIN[2]: raise Err(f"{s.line()}: comparisons do not chain; use && between them")
            if op in ("==", "!=") and (isstr(e) or isstr(r)):
                x = L([A("bytes.eq", l), e, r], e.l0, r.l1); e = x if op == "==" else L([A("not", l), x], e.l0, r.l1); continue
            p = s.OPS.get(op, op)
            if op in s.NARY and isinstance(e, L) and e.kids and isinstance(e.kids[0], A) and e.kids[0].t == p and getattr(e, "nary", False):
                e.kids.append(r); e.l1 = r.l1
            else: e = L([A(p, l), e, r], e.l0, r.l1); e.nary = op in s.NARY
        return e
    def unary(s, nostruct):
        if s.peek() in ("-", "!"):
            op, l = s.next(); x = s.unary(nostruct)
            if op == "-" and isinstance(x, A) and re.match(r"\d", x.t): return A("-" + x.t, l)
            return L([A("neg" if op == "-" else "not", l), x], l, x.l1)
        return s.postfix(nostruct)
    def postfix(s, nostruct):
        e = s.primary(nostruct)
        while True:
            if s.peek() == ".":
                s.next(); f, l = s.ident()
                if s.peek() == "(": raise Err(f"{l}: there are no methods: call {f}(x, ...) with the value as an argument")
                e = L([A(".", l), A(name(f), l), e], e.l0, l)
            elif s.peek() == "[": raise Err(f"{s.line()}: no indexing: get(a, i, default) or bget(s, i, default)")
            else: return e
    def args(s):
        s.eat("("); xs = []
        while s.peek() != ")":
            xs.append(s.expr())
            if s.peek() != ")": s.eat(",")
        return xs, s.eat(")")[1]
    def primary(s, nostruct):
        t, l = s.t[s.i]
        if t == "(":
            s.next(); e = s.expr(); s.eat(")"); return e
        if t == "{": return s.block()
        if t.startswith('"') or re.match(r"\d", t): s.next(); return A(t, l)
        if t in ("true", "false"): s.next(); return A("1" if t == "true" else "0", l)
        if t == "if": return s.ifx()
        if t == "match": return s.match()
        if t == "for": return s.forx()
        if t == "[":
            s.next(); xs = []
            while s.peek() != "]":
                xs.append(s.expr())
                if s.peek() != "]": s.eat(",")
            l1 = s.eat("]")[1]
            if not xs: raise Err(f"{l}: [] has no element type: arr(0, |i| DEFAULT) for an empty array")
            v = s.fresh(); body = xs[-1]
            if len(xs) > 1:
                arms = []
                for k, x in enumerate(xs[:-1]): arms += [L([A("==", l), A(v, l), A(str(k), l)], l, l), x]
                body = L([A("if", l)] + arms + [xs[-1]], l, l1)
            return L([A("arr", l), A(str(len(xs)), l), A(v, l), body], l, l1)
        if t == "<eof>" or not re.match(r"[A-Za-z_]", t) or t in KW: raise Err(f"{l}: expected an expression, found {t!r}")
        # a local, a field read on a local, a dotted call, a path T::x, a struct literal
        s.next()
        if s.local(t) and s.peek() != "(": return A(name(t), l)
        n = name(t)
        while s.peek() == "." and re.match(r"[A-Za-z_]", s.peek(1)) and not s.local(t): s.next(); n += "." + name(s.next()[0])
        if s.peek() == "::":
            s.next()
            if s.peek() == "<":  # turbofish f::<T>(...)
                s.next(); tys = [s.ty()]
                while s.peek() == ",": s.next(); tys.append(s.ty())
                s.eat(">"); n += "<" + " ".join(tyflat(x) for x in tys) + ">"
            else:
                v, vl = s.ident()
                if v == "default": s.eat("("); l1 = s.eat(")")[1]; return L([A("zero", l), A(n, l)], l, l1)
                xs, l1 = s.args() if s.peek() == "(" else ([], vl)
                return L([A("make", l), A(n, l), A(name(v), vl)] + xs, l, l1)
        if s.peek() == "(":
            if n in ("arr", "bytes", "flat") and True:
                s.next(); cnt = s.expr(); s.eat(","); s.eat("|"); v, vl = s.ident(); s.eat("|")
                s.scopes.append({v}); body = s.expr(); s.scopes.pop(); l1 = s.eat(")")[1]
                return L([A(n, l), cnt, A(name(v), vl), body], l, l1)
            xs, l1 = s.args(); return L([A(n, l)] + xs, l, l1)
        if s.peek() == "{" and not nostruct and (s.peek(1) == "}" or s.peek(1) == ".." or s.peek(2) == ":"):
            s.next(); fs = []; base = None
            while s.peek() != "}":
                if s.peek() == "..": s.next(); base = s.expr(); break
                f, fl = s.ident(); s.eat(":"); x = s.expr(); fs.append((name(f), fl, x))
                if s.peek() != "}": s.eat(",")
            l1 = s.eat("}")[1]
            if base is None and n in RECS and [f for f, _, _ in fs] == RECS[n]:
                return L([A("new", l), A(n, l)] + [x for _, _, x in fs], l, l1)
            if base is None and n in RECS and sorted(f for f, _, _ in fs) == sorted(RECS[n]):
                d = {f: x for f, _, x in fs}; return L([A("new", l), A(n, l)] + [d[f] for f in RECS[n]], l, l1)
            return L([A("with", l), A(n, l), base or L([A("zero", l), A(n, l)], l, l)] + [L([A(f, fl), x], fl, x.l1) for f, fl, x in fs], l, l1)
        raise Err(f"{l}: {t} is not a local name here; a function call needs (...): {t}()")
    def ifx(s):
        l0 = s.eat("if")[1]; parts = []
        while True:
            c = s.expr(nostruct=True); b = s.block(); parts += [c, b]
            s.eat("else")
            if s.peek() == "if": s.next(); continue
            e = s.block(); parts.append(e); break
        return L([A("if", l0)] + parts, l0, e.l1)
    def match(s):
        l0 = s.eat("match")[1]; x = s.expr(nostruct=True); s.eat("{"); arms = []; S = None
        while s.peek() != "}":
            sn, sl = s.dotted(); s.eat("::"); v, vl = s.ident()
            if S is None: S = sn
            elif S != sn: raise Err(f"{sl}: every arm names the same enum ({S})")
            bs = []
            if s.peek() == "(":
                s.next()
                while s.peek() != ")":
                    b, bl = s.ident(); bs.append((b, bl))
                    if s.peek() != ")": s.eat(",")
                s.eat(")")
            s.eat("=>"); s.scopes.append({b for b, _ in bs}); e = s.expr(); s.scopes.pop()
            arms.append(L([A(name(v), vl), L([A(name(b) if b != "_" else s.fresh(), bl) for b, bl in bs], vl, vl), e], vl, e.l1))
            if s.peek() != "}": s.eat(",")
        l1 = s.eat("}")[1]
        return L([A("case", l0), A(S, l0), x] + arms, l0, l1)
    def forx(s):
        l0 = s.eat("for")[1]; i, il = s.ident(); s.eat("in"); lo = s.expr(nostruct=True); s.eat(".."); hi = s.expr(nostruct=True)
        s.eat("fold"); a, al = s.ident(); s.eat("="); s.scopes.append({i}); init = s.expr(); s.scopes[-1].add(a); cond = None
        if s.peek() == "while": s.next(); cond = s.expr(nostruct=True)
        b = s.block(); s.scopes.pop()
        if cond is None: return L([A("for", l0), A(name(i), il), lo, hi, A(name(a), al), init, b], l0, b.l1)
        return L([A("while", l0), A(name(i), il), lo, hi, A(name(a), al), init, cond, b], l0, b.l1)

def isstr(e): return isinstance(e, A) and e.t.startswith('"')
def tyflat(t): return t.t if isinstance(t, A) else "(" + " ".join(tyflat(k) for k in t.kids) + ")"

def emit(node, out):
    if isinstance(node, A): out.append((node.t, node.l0)); return
    out.append(("(", node.l0))
    for k in node.kids: emit(k, out)
    out.append((")", node.l1))

RECS = {}
SX = re.compile(r'"(?:\\.|[^"\\])*"|;[^\n]*|[()]|[^\s()";]+')
def known_records(paths):  # field order of every rec and table in the loaded Pure files (for struct literals)
    import os
    seen = set()
    def load(p):
        if p in seen or not os.path.exists(p): return
        seen.add(p); src = open(p, errors="replace").read()
        first = src.split("\n", 1)[0]
        if first.startswith("; load:") or first.startswith("// load:"):
            for q in first.split(":", 1)[1].split(): load(resolve(q, p))
        if p.endswith(".pr"): return
        for m in re.finditer(r"\((rec|table) ([^\s()]+)((?:\s*\([^\s()]+ (?:[^\s()]+|\(arr [^()]+\))\))*)", src):
            RECS.setdefault(m.group(2), re.findall(r"\(([^\s()]+) (?:[^\s()]+|\(arr [^()]+\))\)", m.group(3)))
    for p in paths: load(p)

def resolve(q, p):
    import os
    d = os.path.dirname(os.path.abspath(p)); cands = [q]
    while True:
        cands.append(os.path.join(d, q)); nd = os.path.dirname(d)
        if nd == d: break
        d = nd
    cands.append(os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), q))
    for c in cands:
        if os.path.exists(c): return c
    return q

def translate(src, path="x.pr"):
    lines = src.split("\n"); head = ""
    if lines and lines[0].startswith("// load:"): head = ";" + lines[0][2:]; src = "\n" + "\n".join(lines[1:])
    known_records([path])
    p = P(lex(src)); items = p.items()
    for it in items:  # records declared in this file
        if isinstance(it, L) and it.kids[0].t == "rec": RECS[it.kids[1].t] = [f.kids[0].t for f in it.kids[2:]]
    p = P(lex(src)); items = p.items()
    toks = []
    for it in items: emit(it, toks)
    out, cur, prev, depth = [head], 1, "(", 0
    for t, l in toks:
        if t == ")": depth -= 1
        if l > cur: out.append("\n" * (l - cur) + ("  " if depth else "")); cur = l
        elif not (prev == "(" or t == ")"): out.append(" ")
        out.append(t); prev = t
        if t == "(": depth += 1
    return "".join(out) + "\n"

if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    try: open(dst, "w").write(translate(open(src).read(), src))
    except Err as e: sys.stderr.write(f"{src}:{e}\n"); sys.exit(1)
