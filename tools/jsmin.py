#!/usr/bin/env python3
"""Shrinks a JavaScript file for serving: drops comments, indentation and the spaces that no token needs, keeps line
breaks (so automatic semicolon insertion reads the code as before), and renames the file's own variables, parameters
and functions to the shortest free names, the most used first.  Strings are copied as they are.  It refuses a
regular-expression literal or a template literal rather than guess where one ends.

    python3 tools/jsmin.py framework/ui.js ./wasm-host.js=src/wasm-host.js > framework/ui.min.js   (generated: never edit)

Each SPEC=FILE folds FILE in place of the line that imports from SPEC, its exports made plain declarations, so the
served copy is one request.  The names FILE declares must not clash with the importer's (refused if one does).

Renaming is one map for the whole file, not per scope: every identifier spelled N becomes the same new name, so the
shadowing between scopes is exactly what it was, and a new name is never one that stays (a global, an export, a
keyword).  A name is renamed only if the file declares it (const, let, var, function, a parameter, catch) and it is
not a global the file may also mean (GLOBALS).  Property names (after a dot, object keys, methods) never change;
a shorthand {n} becomes {n:new}.  This holds for the subset the shims are written in: no with, eval, labels,
classes or computed keys; a file outside it is the author's to check (the browser tests run the minified copies).
"""
import re, sys

KEYWORDS = set("""break case catch class const continue debugger default delete do else export extends finally for function
if import in instanceof new return super switch this throw try typeof var void while with yield let static async await
of get set null true false undefined NaN Infinity arguments eval enum implements interface package private protected
public""".split())
GLOBALS = set("""window self document location history navigator localStorage sessionStorage console globalThis
addEventListener removeEventListener dispatchEvent requestAnimationFrame cancelAnimationFrame scrollTo scroll matchMedia
getComputedStyle fetch setTimeout clearTimeout setInterval clearInterval queueMicrotask structuredClone URL
URLSearchParams FormData Blob File Image WebSocket XMLHttpRequest ResizeObserver MutationObserver TextEncoder TextDecoder
WebAssembly Intl Math JSON Number String Object Array Map Set WeakMap WeakSet Promise Date BigInt Symbol Error DataView
Uint8Array ArrayBuffer parseFloat parseInt isNaN caches clients name status open close event top parent frames length
origin print alert confirm prompt stop focus blur performance crypto atob btoa import""".split())
OBJ_BEFORE = set("= ( , : [ ? return || && ?? const let var".split())
OPS = "=== !== **= ... ??= ||= &&= >>> => ?. ?? == != && || ++ -- += -= *= /= %= <= >= << >> **".split()  # a { after one of these opens an object (or pattern)

def tokens(src):
    """(text, gap) pairs; gap: whitespace or a comment came before it.  Line breaks are tokens of their own."""
    out, i, n, gap = [], 0, len(src), False
    word = lambda c: c.isalnum() or c in "_$"
    while i < n:
        c = src[i]
        if c == "/" and src.startswith("//", i):
            i = src.find("\n", i); i = n if i < 0 else i; gap = True
        elif c == "/" and src.startswith("/*", i):
            i = src.index("*/", i) + 2; gap = True
        elif c in "\"'":
            j = i + 1
            while src[j] != c:
                if src[j] == "\\": j += 1
                if src[j] == "\n": raise SystemExit("jsmin: newline in a string")
                j += 1
            out.append((src[i:j + 1], gap)); gap = False; i = j + 1
        elif c == "`": raise SystemExit("jsmin: template literals are not supported")
        elif c == "\n":
            out.append(("\n", gap)); i += 1; gap = True
        elif c.isspace(): i += 1; gap = True
        elif c == "/":
            prev = next((t for t, _ in reversed(out) if t != "\n"), "")
            if not prev or prev[-1] in "(,=:[!&|?{};+-*%<>~^" or prev in ("return", "typeof"):
                raise SystemExit("jsmin: a regular expression literal is not supported")
            out.append(("/", gap)); gap = False; i += 1
        elif word(c):
            j = i
            while j < n and word(src[j]): j += 1
            out.append((src[i:j], gap)); gap = False; i = j
        else:
            op = next((o for o in OPS if src.startswith(o, i) and not (o == "?." and src[i + 2:i + 3].isdigit())), c)
            out.append((op, gap)); gap = False; i += len(op)
    return out

ident = lambda t: (t[0].isalpha() or t[0] in "_$") and t not in KEYWORDS

def mangle(toks):
    ts = [t for t, _ in toks]
    code = [k for k, t in enumerate(ts) if t != "\n"]  # indices of real tokens
    nxt = {code[a]: code[a + 1] for a in range(len(code) - 1)}
    prv = {code[a + 1]: code[a] for a in range(len(code) - 1)}
    P = lambda k: ts[prv[k]] if k in prv else ""
    N = lambda k: ts[nxt[k]] if k in nxt else ""
    def N2(k): return N(nxt[k]) if k in nxt else ""
    # brackets: for each token, the innermost open bracket's kind ("(", "[", "{" block, "o" object)
    inner, stack, match, casing, colon = {}, [], {}, None, set()
    for k in code:
        t = ts[k]; inner[k] = stack[-1][0] if stack else ""
        if t in ("case", "default"): casing = len(stack)
        elif t == ":" and casing == len(stack): colon.add(k); casing = None  # a { after case X: is a block
        if t in "([": stack.append((t, k))
        elif t == "{": stack.append(("o" if P(k) in OBJ_BEFORE and prv.get(k) not in colon else "{", k))
        elif t in ")]}":
            o = stack.pop(); match[k] = o[1]; match[o[1]] = k
    declared, keep = set(), set()
    prop, key, short = set(), set(), set()  # token positions: after a dot, an object key, a shorthand property
    for k in code:
        t = ts[k]
        if not ident(t): continue
        p, q = P(k), N(k)
        if p in (".", "?."): prop.add(k); continue
        if inner[k] == "o" and p in ("{", ",") and (q in (":", "(") or (t in ("get", "set") and ident(q))): key.add(k); continue
        if inner[k] == "o" and P(prv[k]) in ("{", ",") and p in ("get", "set"): key.add(k); continue
        if inner[k] == "o" and p in ("{", ",") and q in (",", "}"): short.add(k)
        if p in ("const", "let", "var", "function") or (p == "(" and P(prv[k]) == "catch"): declared.add(t)
        if p == "export" or P(prv[k]) == "export": keep.add(t)
        if q == "=>": declared.add(t)
        if p == "," and q == "=" : declared.add(t)  # a further declarator, or a default parameter
    # declarator lists: const a = 1, b, [c] = x (up to the end of the statement at the same depth)
    depth, d = {}, 0
    for k in code:
        if ts[k] in ")]}": d -= 1
        depth[k] = d
        if ts[k] in "([{": d += 1
    for k in code:
        if ts[k] not in ("const", "let", "var"): continue
        j = k
        while j in nxt:
            pj = j; j = nxt[j]
            if depth[j] < depth[k] or (depth[j] == depth[k] and ts[j] in (";", "of", "in")): break
            if depth[j] == depth[k] and any(ts[i] == "\n" for i in range(pj + 1, j)) and ts[pj] != ",": break
            if depth[j] == depth[k] and ident(ts[j]) and ts[pj] in (",", "const", "let", "var"): declared.add(ts[j])
    # parameter lists: ( ... ) =>, function NAME ( ... ), and methods NAME ( ... ) {
    for k in code:
        if ts[k] != ")": continue
        o = match[k]; before = P(o)
        if not (N(k) == "=>" or (N(k) == "{" and ident(before)) or (before and P(prv[o]) == "function")): continue
        for j in code:
            if o < j < k and inner[j] == "(" and ident(ts[j]) and P(j) in ("(", ",", "[") and N(j) in (",", ")", "=", "]"): declared.add(ts[j])
    # array patterns after const/let: const [a, , b] = ...
    for k in code:
        if ts[k] == "[" and P(k) in ("const", "let", "var"):
            for j in code:
                if k < j < match[k] and ident(ts[j]) and P(j) in ("[", ",") and N(j) in (",", "]"): declared.add(ts[j])
    rename = {t for t in declared if t not in keep and t not in GLOBALS and t not in KEYWORDS}
    stay = {ts[k] for k in code if ident(ts[k]) and ts[k] not in rename}  # identifiers that keep their names
    count = {}
    for k in code:
        if ts[k] in rename and k not in prop and k not in key: count[ts[k]] = count.get(ts[k], 0) + 1
    first = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_$"; rest = first + "0123456789"
    def names():
        for c in first: yield c
        for c in first:
            for d in rest: yield c + d
        for c in first:
            for d in rest:
                for e in rest: yield c + d + e
    # Names whose scopes do not meet may share a new name: each occurrence's region (its innermost block, past any
    # parameter list, pattern or object around it) holds whatever it could be declaring, so a name's regions hold every
    # scope it is bound in; A and C can be one name if no occurrence of either lies in a region of the other.
    parent, span, stack = {}, {-1: (0, len(ts))}, [-1]
    for k in code:
        parent[k] = stack[-1]
        if ts[k] in "([{": stack.append(k)
        elif ts[k] in ")]}": o = stack.pop(); span[o] = (o, k)
    kind = lambda b: "" if b < 0 else ("o" if ts[b] == "{" and inner.get(nxt.get(b)) == "o" else ts[b])
    def region(k):
        b = parent[k]
        while b >= 0 and kind(b) in ("(", "[", "o"): b = parent[b]
        return span[b]
    occ, regions = {}, {}
    for k in code:
        if ts[k] in count and k not in prop and k not in key:
            occ.setdefault(ts[k], []).append(k); regions.setdefault(ts[k], set()).add(region(k))
    inside = lambda ks, rs: any(a <= k <= b for k in ks for a, b in rs)
    pool = [s for s in names() if s not in KEYWORDS and s not in GLOBALS and s not in stay]
    new, users = {}, {}
    for t in sorted(count, key=lambda t: (-count[t], t)):
        for z in pool:
            if all(not inside(occ[t], regions[c]) and not inside(occ[c], regions[t]) for c in users.get(z, ())):
                new[t] = z; users.setdefault(z, []).append(t); break
    out = []
    for k, (t, g) in enumerate(toks):
        if t in new and k not in prop and k not in key:
            out.append((t + ":" + new[t] if k in short else new[t], g))
        elif t in ("true", "false", "undefined") and k in prv and ts[prv[k]] not in (".", "?."): out.append(({"true": "!0", "false": "!1"}.get(t, "void 0"), g))
        else: out.append((t, g))
    return out

CONT = set(") ] } , : . ?. ? ; else catch finally = == === != !== < > <= >= && || ?? + - * / % ** => += -= *= /= %= ??= ||= &&= in of instanceof & | ^ << >> >>>".split())
AFTER = set("( [ { , ; : ? => = == === != !== < > <= >= && || ?? + - * / % ** += -= *= /= %= ??= ||= &&= ! ~ & | ^ << >> >>> else do typeof new in of instanceof void delete await case".split())
def statements(toks):
    """Line breaks out: each is dropped where the code reads the same without it, made ';' where it ended a statement
    (automatic semicolon insertion), and kept only after return, break, continue, throw and before ++ or --; a ';'
    before '}' goes too."""
    ts = [t for t, _ in toks]
    opener, stack = {}, []
    for k, t in enumerate(ts):
        if t in "([{": stack.append(k)
        elif t in ")]}": opener[k] = stack.pop()
    prev = lambda k: next((j for j in range(k - 1, -1, -1) if ts[j] != "\n"), -1)
    header = lambda k: ts[k] == ")" and ts[prev(opener[k])] in ("if", "for", "while", "with")  # ) before a body
    out, start, depth = [], {}, 0
    for k, (t, g) in enumerate(toks):
        if t == "\n":
            p = next((j for j in range(len(out) - 1, -1, -1) if out[j][0] != "\n"), -1)
            q = next((ts[j] for j in range(k + 1, len(ts)) if ts[j] != "\n"), "")
            if p < 0 or not q or (out and out[-1][0] == "\n"): continue
            pt = out[p][0]
            if q in ("++", "--") or pt in ("return", "break", "continue", "throw"): out.append(("\n", g))
            elif q in CONT or pt in AFTER or q[0] in "([+-/" or (pt == ")" and header(out[p][2])): pass
            elif pt == "}" and ts[prev(opener[out[p][2]])] not in OBJ_BEFORE | {"=>"}: pass  # a block's end ends its statement
            else: out.append((";", g, k))
            continue
        if t == "}" and out and out[-1][0] == ";":
            b = prev(out[-1][2]) if len(out[-1]) > 2 else -1
            if not (b >= 0 and (ts[b] == "else" or (ts[b] == ")" and header(b)))): out.pop()
        if t == "}" and out and out[-1][0] == ",": out.pop()  # {a, b,} is {a, b}
        if t in ("const", "let") and out and out[-1][0] == ";" and start.get(depth) == t:
            out[-1] = (",", g, out[-1][2]); continue  # const a = 1; const b = 2 is const a = 1, b = 2
        if t == ")" and out and out[-1][0] == "(" and ident(ts[prev(prev(k))]) and ts[prev(prev(prev(k)))] == "new" and next((ts[j] for j in range(k + 1, len(ts)) if ts[j] != "\n"), "") not in (".", "?.", "(", "["):
            out.pop(); continue  # new X() is new X
        if not out or out[-1][0] in (";", "{", "}", ":") and t not in (";", "}"): start[depth] = t  # the statement's first token
        if t in "([{": depth += 1
        elif t in ")]}": depth -= 1
        out.append((t, g, k))
    return [(o[0], o[1]) for o in out]

def join(toks):
    out = []
    word = lambda c: c.isalnum() or c in "_$"
    for t, gap in toks:
        if t == "\n":
            if out and out[-1] != "\n": out.append("\n")
            continue
        if out and word(out[-1][-1]) and word(t[0]): out.append(" ")
        elif gap and out and out[-1][-1] in "+-" and t[0] == out[-1][-1]: out.append(" ")  # a + +b stays apart; a++ stays one
        out.append(t)
    s = "".join(out).strip("\n") + "\n"
    return s.replace(" \n", "\n")

def minify(src, rename=True):
    t = tokens(src)
    return join(statements(mangle(t) if rename else t))

def inline(src, spec, path):
    line = re.search(r'^import \{[^}]*\} from "' + re.escape(spec) + r'";\n', src, re.M)
    if not line: raise SystemExit("jsmin: no import from " + spec)
    body = re.sub(r"^export ", "", open(path).read(), flags=re.M)
    names = set(re.findall(r"^(?:const|let|function|async function) +([\w$]+)", body, re.M))
    names |= {n for d in re.findall(r"^const (.*)", body, re.M) for n in re.findall(r"(?:^|,)\s*([\w$]+)\s*=", d)}
    rest = src[:line.start()] + src[line.end():]
    clash = [n for n in sorted(names) if re.search(r"(?:^|[^\w$.])(?:const|let|var|function)\s+" + re.escape(n) + r"\b", rest)]
    if clash: raise SystemExit("jsmin: " + path + " declares " + ", ".join(clash) + " already declared by the importer")
    return src[:line.start()] + body + "\n" + src[line.end():]

if __name__ == "__main__":
    src = open(sys.argv[1]).read()
    for a in sys.argv[2:]: src = inline(src, *a.split("=", 1))
    sys.stdout.write(minify(src))
