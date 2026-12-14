#!/usr/bin/env python3
# Ports Rails mail templates (ERB) and their YAML translations to Pure templates over framework/email.pure and
# framework/i18n.pure (docs/mail.md, "Porting templates").  Mechanical: every construct it cannot translate becomes an
# argument the caller supplies, named after the Ruby it replaces, so the output always type-checks and a person (or an
# agent) ports only the logic, never the markup or the copy.
#   python3 tools/erb2pure.py APP OUT [TEMPLATE...]     APP: a Rails root; OUT: a directory for the .pure files
# With no TEMPLATE it ports every *.html.erb and bare *.erb under APP/app/views/*mailer*/ (text parts are not ported:
# email.text-of derives the text part from the HTML).  It writes one file per template, catalogs.pure for the shared
# strings, load.txt (the files in load order) and report.txt (what became an argument, per template).
#
# What it translates:
#   HTML elements and attributes      html.el / html.void / html.attr (inline styles kept; URL attributes filtered)
#   text                              html.text, whitespace collapsed
#   <%= email_t("k", a: x) %>          (email.rich (N.tr loc (make N.t k)) (arr ...)): the key's YAML in every locale becomes a
#   trial_t trial_html *_common_t      sum variant and one catalog function per locale; %{a} -> %1 by the English order
#   count: n                          plural forms joined with | in the locale's CLDR order (i18n.choose)
#   @var, @var.attr, local            a bytes field of the template's args record
#   <% if / unless / elsif / else %>  (if (. N.args cK a) ...), an int field per condition; c ? a : b too
#   loops, render, other helpers      an html (or bytes) field per occurrence: the caller renders it
import html as htmlmod, json, os, re, sys, yaml

APP, OUT = sys.argv[1], sys.argv[2]
LOC = os.path.join(APP, "config/locales/frontend/splash")
CATS = ["zero", "one", "two", "few", "many", "other"]
# the plural categories each language uses (CLDR, integers), as framework/i18n.pure's i18n.cats has them
LANG_CATS = {"en": "one other", "fr": "one other", "de": "one other", "es": "one other", "it": "one other", "nl": "one other", "pt": "one other",
             "fi": "one other", "cs": "one few other", "vi": "other", "pl": "one few many", "ru": "one few many", "ja": "other"}
VOID = {"br", "hr", "img", "meta", "input", "link", "col", "area", "base", "wbr"}

def ident(s): return re.sub(r"[^a-z0-9]+", "-", s.lower()).strip("-") or "x"
def pstr(s): return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'

# ---- catalogs: frontend.splash.email_<name>.<key> in every locale
cat_cache = {}
def catalog(scope):
    if scope not in cat_cache:
        d, out = os.path.join(LOC, scope), {}
        if os.path.isdir(d):
            for f in sorted(os.listdir(d)):
                if not f.endswith(".yml"): continue
                lang = f[:-4]
                try: y = yaml.safe_load(open(os.path.join(d, f)))
                except Exception: continue
                node = (((y or {}).get(lang) or {}).get("frontend") or {}).get("splash", {}).get(scope)
                flat = {}
                def walk(n, pre):
                    if isinstance(n, dict) and not (set(n) <= set(CATS) and "other" in n):
                        for k, v in n.items(): walk(v, pre + [str(k)])
                    else: flat[".".join(pre)] = n
                walk(node or {}, [])
                out[lang] = flat
        cat_cache[scope] = out
    return cat_cache[scope]

class Cat:  # the keys one Pure catalog uses, with their variables in English order
    def __init__(self, name, scope): self.name, self.scope, self.keys, self.notes = name, scope, {}, []
    def use(self, key):
        c = catalog(self.scope)
        en = c.get("en", {}).get(key)
        if en is None: self.notes.append("missing key %s.%s" % (self.scope, key)); en = key
        sample = en["other"] if isinstance(en, dict) else str(en)
        vars_ = [v for v in dict.fromkeys(re.findall(r"%\{(\w+)\}", sample)) if v != "count"]
        if isinstance(en, dict) and "%{count}" in sample: vars_ = ["count"] + vars_
        self.keys.setdefault(key, (vars_, isinstance(en, dict)))
        return self.keys[key]
    def tpl(self, lang, key):
        vars_, plural = self.keys[key]
        v = catalog(self.scope).get(lang, {}).get(key)
        if v is None: v = catalog(self.scope).get("en", {}).get(key, key)
        def conv(s):
            s = str(s).replace("%", "%%").replace("|", "%|")
            return re.sub(r"%%\{(\w+)\}", lambda m: "%" + str(vars_.index(m.group(1)) + 1) if m.group(1) in vars_ else "%%{" + m.group(1) + "}", s)
        if isinstance(v, dict):
            cats = LANG_CATS.get(lang, "one other").split()
            return "|".join(conv(v.get(k, v.get("other", ""))) for k in cats)
        return conv(v)
    def pure(self):
        if not self.keys: return ""
        langs = sorted(set(l for l in catalog(self.scope) if catalog(self.scope)[l]) | {"en"})
        n = self.name
        out = ["(sum %s.t %s)" % (n, " ".join("(%s)" % ident(k) for k in self.keys))]
        for l in langs:
            arms = " ".join("(%s () %s)" % (ident(k), pstr(self.tpl(l, k))) for k in self.keys)
            out.append("(def %s.t.%s ((m %s.t)) bytes (case %s.t m %s))" % (n, l, n, n, arms))
        body = "(%s.t.en m)" % n
        for l in langs:
            if l != "en": body = "(if (== loc (i18n.code %s)) (%s.t.%s m) %s)" % (pstr(l), n, l, body)
        out.append("(def %s.tr (loc (m %s.t)) bytes %s)" % (n, n, body))
        # every string in every locale is well formed: its %N name arguments it is given, a plural has the locale's forms
        for l in langs:
            checks = ["(i18n.ok (%s.t.%s (make %s.t %s)) %d (i18n.code %s) %d)" % (n, l, n, ident(k), len(v), pstr(l), int(p)) for k, (v, p) in self.keys.items()]
            c = checks[0]
            for x in checks[1:]: c = "(and %s %s)" % (c, x)
            out.append("(test %s-%s-well-formed %s)" % (n, l, c))
        return "\n".join(out) + "\n"

# ---- Ruby expressions: a small subset, anything else is an argument
TOK = re.compile(r'\s*(?:(?P<str>"(?:[^"\\]|\\.)*"|\'[^\']*\')|(?P<num>\d+)|(?P<sym>\w+:(?!:))|(?P<id>@?[A-Za-z_]\w*[?!]?)|(?P<op>\|\||&&|::|[().,?:!]))')
def rtoks(s):
    out, i = [], 0
    while i < len(s):
        m = TOK.match(s, i)
        if not m or m.end() == i:
            if s[i:].strip() == "": break
            return None
        for k in ("str", "num", "sym", "id", "op"):
            if m.group(k) is not None: out.append((k, m.group(k))); break
        i = m.end()
    return out

class T:  # one template being ported
    def __init__(self, name, scope, cats):
        self.name, self.scope, self.cats = name, scope, cats
        self.fields, self.holes, self.notes = {}, [], []
    def field(self, name, typ, why=None):
        f = ident(name)
        if f in self.fields and self.fields[f] != typ: f = f + "-" + typ
        self.fields.setdefault(f, typ)
        if why: self.holes.append((f, why))
        return "(. %s.args %s a)" % (self.name, f)
    def hole(self, ruby, typ):
        n = "x%d" % (len(self.holes) + 1)
        return self.field(n, typ, ruby.strip())
    # parse
    def expr(self, src):
        t = rtoks(src.strip())
        if t is None: return None
        self.t, self.i = t, 0
        try:
            r = self.ternary()
            if self.i != len(self.t): return None
            return r
        except (IndexError, ValueError): return None
    def peek(self): return self.t[self.i] if self.i < len(self.t) else (None, None)
    def take(self, v=None):
        k, x = self.t[self.i]
        if v is not None and x != v: raise ValueError(x)
        self.i += 1; return k, x
    def ternary(self):
        c = self.orx()
        if self.peek()[1] == "?":
            self.take("?"); a = self.ternary(); self.take(":"); b = self.ternary()
            return ("if", c, a, b)
        return c
    def orx(self):
        a = self.unary()
        while self.peek()[1] in ("||", "&&"):
            op = self.take()[1]; b = self.unary(); a = (op, a, b)
        return a
    def unary(self):
        if self.peek()[1] == "!": self.take(); return ("not", self.unary())
        return self.post()
    def post(self):
        k, x = self.take()
        if k == "str": e = ("str", x[1:-1].encode().decode("unicode_escape") if x[0] == '"' else x[1:-1])
        elif k == "num": e = ("num", int(x))
        elif k == "id":
            if self.peek()[1] == "(":
                self.take("("); args, kw = [], {}
                while self.peek()[1] != ")":
                    if self.peek()[0] == "sym": key = self.take()[1][:-1]; kw[key] = self.ternary()
                    else: args.append(self.ternary())
                    if self.peek()[1] == ",": self.take(",")
                self.take(")"); e = ("call", x, args, kw)
            elif self.peek()[0] == "str" or self.peek()[0] == "sym":  # call without parentheses
                args, kw = [], {}
                while self.i < len(self.t) and self.peek()[1] not in ("?", ":", "||", "&&", ")"):
                    if self.peek()[0] == "sym": key = self.take()[1][:-1]; kw[key] = self.ternary()
                    else: args.append(self.ternary())
                    if self.peek()[1] == ",": self.take(",")
                    else: break
                e = ("call", x, args, kw)
            else: e = ("var", x)
        elif x == "(": e = self.ternary(); self.take(")")
        else: raise ValueError(x)
        while self.peek()[1] == ".":
            self.take("."); m = self.take()[1]
            if self.peek()[1] == "(": raise ValueError("method args")
            e = ("attr", e, m)
        return e
    # generate: returns (code, type) with type html | bytes | int
    def gen(self, e, ruby):
        k = e[0]
        if k == "str": return pstr(e[1]), "bytes"
        if k == "num": return str(e[1]), "int"
        if k in ("var", "attr"):
            parts, x = [], e
            while x[0] == "attr":
                if x[2] in ("present?", "presence", "to_s", "strip", "html_safe"): x = x[1]; continue
                parts.append(x[2]); x = x[1]
            if x[0] != "var": return self.hole(rb(e), "bytes"), "bytes"
            name = "-".join([x[1].lstrip("@")] + parts[::-1])
            return self.field(name, "bytes"), "bytes"
        if k == "if":
            c = self.cond(e[1], ruby); a, ta = self.gen(e[2], ruby); b, tb = self.gen(e[3], ruby)
            if ta != tb: a, b, ta = self.as_html(a, ta), self.as_html(b, tb), "html"
            return "(if %s %s %s)" % (c, a, b), ta
        if k in ("||",):
            a, ta = self.gen(e[1], ruby); b, tb = self.gen(e[2], ruby)
            if ta == tb == "bytes": return "(let v %s (if (> (len v) 0) v %s))" % (a, b), "bytes"
            return self.hole(rb(e), "bytes"), "bytes"
        if k == "call": return self.call(e, rb(e))
        return self.hole(rb(e), "bytes"), "bytes"
    def as_html(self, c, t): return c if t == "html" else "(html.text %s)" % (c if t == "bytes" else "(bytes.format-int %s)" % c)
    def cond(self, e, ruby):
        if e[0] == "not": return "(not %s)" % self.cond(e[1], ruby)
        if e[0] in ("||", "&&"): return "(%s %s %s)" % ("or" if e[0] == "||" else "and", self.cond(e[1], ruby), self.cond(e[2], ruby))
        if e[0] in ("var", "attr"):
            code, t = self.gen(e, ruby)
            return "(> (len %s) 0)" % code
        return self.field("c%d" % (len(self.holes) + 1), "int", rb(e))
    CATFN = {"email_t": ("own", False), "email_text_t": ("own", False), "email_common_t": ("common", False), "trial_t": ("trial", False),
             "trial_html": ("trial", True), "trial_common_t": ("trial-common", False), "trial_common_html": ("trial-common", True)}
    def call(self, e, ruby):
        _, fn, args, kw = e
        if fn in self.CATFN and args and args[0][0] == "str":
            which, _ = self.CATFN[fn]
            cat = self.cats[which]
            vars_, plural = cat.use(args[0][1])
            vals = []
            for v in vars_:
                if v == "count": continue
                if v in kw: c, t = self.gen(kw[v], rb(kw[v])); vals.append(c if t == "bytes" else "(bytes.format-int %s)" % c if t == "int" else self.hole(rb(kw[v]), "bytes"))
                else: vals.append('""'); self.notes.append("%s(%s) lacks %s" % (fn, args[0][1], v))
            tpl = "(%s.tr loc (make %s.t %s))" % (cat.name, cat.name, ident(args[0][1]))
            if plural:
                n = kw.get("count")
                cnt = self.gen(n, ruby)[0] if n else "0"
                if n and self.gen(n, ruby)[1] != "int": cnt = self.field("count", "int")
                tpl = "(i18n.choose loc %s %s)" % (tpl, cnt)
                if "count" in vars_: vals = ["(bytes.format-int %s)" % cnt] + vals
            arr = "(arr %d i %s)" % (len(vals), self.pick(vals, "\"\"")) if vals else "(arr 0 i \"\")"
            return "(email.rich %s %s)" % (tpl, arr), "html"
        if fn in ("render",) or fn.endswith("_html") or fn in ("link_to", "safe_join", "image_tag", "content_tag", "raw", "simple_format", "mail_to"):
            return self.hole(ruby, "html"), "html"
        return self.hole(ruby, "bytes"), "bytes"
    def pick(self, xs, dflt):
        if len(xs) == 1: return xs[0]
        out = dflt
        for j in range(len(xs) - 1, -1, -1): out = "(if (== i %d) %s %s)" % (j, xs[j], out) if j < len(xs) - 1 else xs[j]
        return out
    def out_expr(self, ruby):  # <%= ruby %>
        e = self.expr(ruby)
        if e is None:
            typ = "html" if re.match(r"\s*(render|link_to|safe_join|raw|image_tag|content_tag|\w+_html)\b", ruby) else "bytes"
            return self.as_html(self.hole(ruby, typ), typ), None
        c, t = self.gen(e, ruby)
        return self.as_html(c, t), None
    def attr_value(self, pieces):  # literal text and <%= %> pieces -> bytes
        parts = []
        for kind, v in pieces:
            if kind == "text":
                if v: parts.append(pstr(htmlmod.unescape(v)))
            else:
                flag, v = v
                if flag == "#": continue
                if flag != "=": return self.hole("attribute with <%% %s %%>" % v.strip(), "bytes")
                e = self.expr(v); c, t = self.gen(e, v) if e else (self.hole(v, "bytes"), "bytes")
                parts.append(c if t == "bytes" else "(bytes.format-int %s)" % c if t == "int" else self.hole(v, "bytes"))
        if not parts: return '""'
        while len(parts) > 1:
            parts = ["(bytes.concat %s %s)" % (parts[i], parts[i + 1]) if i + 1 < len(parts) else parts[i] for i in range(0, len(parts), 2)]
        return parts[0]

def rb(e):  # an expression back as Ruby, to name the argument that replaces it
    k = e[0]
    if k == "str": return '"%s"' % e[1]
    if k == "num": return str(e[1])
    if k == "var": return e[1]
    if k == "attr": return rb(e[1]) + "." + e[2]
    if k == "not": return "!" + rb(e[1])
    if k == "if": return "%s ? %s : %s" % (rb(e[1]), rb(e[2]), rb(e[3]))
    if k in ("||", "&&"): return "%s %s %s" % (rb(e[1]), k, rb(e[2]))
    if k == "call": return "%s(%s)" % (e[1], ", ".join([rb(a) for a in e[2]] + ["%s: %s" % (n, rb(v)) for n, v in e[3].items()]))
    return "?"

def cat_html(xs):
    xs = [x for x in xs if x]
    if not xs: return "(html.empty)"
    while len(xs) > 1:
        g = []
        for i in range(0, len(xs), 6):
            ch = xs[i:i + 6]
            g.append(ch[0] if len(ch) == 1 else "(html.cat%s %s)" % ("" if len(ch) == 2 else len(ch), " ".join(ch)))
        xs = g
    return xs[0]

ERB = re.compile(r"<%(-|=|#)?(.*?)-?%>", re.S)
HT = re.compile(r"<!--.*?-->|<(/?)([A-Za-z][\w:-]*)((?:[^>\"']|\"[^\"]*\"|'[^']*')*)>", re.S)
ATTR = re.compile(r"([^\s=/]+)(?:\s*=\s*(\"[^\"]*\"|'[^']*'|[^\s>]+))?")

def port(path, name, cats):
    src = open(path).read()
    t = T(name, None, cats)
    erbs = []
    def keep(m):
        erbs.append((m.group(1) or "", m.group(2)))
        return "\x00%d\x00" % (len(erbs) - 1)
    s = ERB.sub(keep, src)
    def split_erb(text):  # text with sentinels -> [("text", s) | ("erb", (kind, code))]
        out = []
        for j, part in enumerate(re.split(r"\x00(\d+)\x00", text)):
            if j % 2 == 0: out.append(("text", part))
            else: out.append(("erb", erbs[int(part)]))
        return out
    # a tree: ["root"|"el"|"if"|"loop", ...children]
    root = {"k": "root", "kids": []}; stack = [root]
    def add(x): stack[-1]["kids"].append(x)
    pos, fail = 0, None
    for m in list(HT.finditer(s)) + [None]:
        text = s[pos:m.start()] if m else s[pos:]
        for kind, v in split_erb(text):
            if kind == "text":
                if v: add({"k": "text", "v": v})
                continue
            flag, code = v; c = code.strip()
            if flag == "#": continue
            if flag == "=": add({"k": "out", "v": c}); continue
            w = c.split(None, 1)[0] if c else ""
            if w in ("if", "unless"):
                node = {"k": "if", "conds": [("not " if w == "unless" else "") + c[len(w):].strip()], "arms": [[]], "kids": None}
                node["kids"] = node["arms"][0]; add(node); stack.append(node)
            elif w in ("elsif", "else"):
                top = stack[-1]
                if top["k"] != "if": fail = fail or "%s outside if (an element opened in one branch)" % w; continue
                top["conds"].append(c[5:].strip() if w == "elsif" else None); top["arms"].append([]); top["kids"] = top["arms"][-1]
            elif w == "end":
                if stack[-1]["k"] not in ("if", "loop"): fail = fail or "end closes an element"; continue
                stack.pop()
            elif re.search(r"\bdo\b(\s*\|[^|]*\|)?\s*$", c):
                node = {"k": "loop", "v": c, "kids": []}; add(node); stack.append(node)
            else:
                t.holes.append(("-", "statement: " + c)); t.notes.append("statement not ported: " + c)
        if not m: break
        pos = m.end()
        if m.group(0).startswith("<!--"): continue
        close, tag, rest = m.group(1), m.group(2).lower(), m.group(3)
        if close:
            while stack[-1]["k"] == "el" and stack[-1]["tag"] != tag and stack[-1]["tag"] in ("p", "li", "td", "tr", "th"): stack.pop()
            if stack[-1]["k"] == "el" and stack[-1]["tag"] == tag: stack.pop()
            else: fail = fail or "</%s> does not close the element opened in the same block" % tag
            continue
        attrs = []
        for am in ATTR.finditer(rest.rstrip("/")):
            n, v = am.group(1), am.group(2)
            if v and v[0] in "\"'": v = v[1:-1]
            attrs.append((n.lower(), split_erb(v) if v is not None else None))
        node = {"k": "el", "tag": tag, "attrs": attrs, "kids": []}
        add(node)
        if tag not in VOID and not rest.rstrip().endswith("/"): stack.append(node)
    while len(stack) > 1 and stack[-1]["k"] == "el" and stack[-1]["tag"] in ("p", "li", "td", "tr", "th", "body", "html"): stack.pop()
    if len(stack) > 1: fail = fail or "unclosed <%s>" % stack[-1].get("tag", stack[-1]["k"])
    if fail: return None, t, fail
    def emit(n):
        k = n["k"]
        if k == "text":
            v = re.sub(r"\s+", " ", htmlmod.unescape(n["v"]))
            return "(html.text %s)" % pstr(v) if v.strip() or v == " " else ("(html.text \" \")" if v else "")
        if k == "out": return t.out_expr(n["v"])[0]
        if k == "loop": return t.hole("loop: " + n["v"], "html")
        if k == "if":
            arms = [cat_html([emit(x) for x in a]) for a in n["arms"]]
            out = "(html.empty)" if n["conds"][-1] is not None else arms[-1]
            for j in range(len(n["conds"]) - 1, -1, -1):
                cnd = n["conds"][j]
                if cnd is None: continue
                neg = cnd.startswith("not ")
                e = t.expr(cnd[4:] if neg else cnd)
                c = t.cond(e, cnd) if e else t.field("c%d" % (len(t.holes) + 1), "int", cnd)
                out = "(if %s%s%s %s %s)" % ("(not " if neg else "", c, ")" if neg else "", arms[j], out)
            return out
        if k == "el":
            al = []
            for an, av in n["attrs"]:
                if av is None: al.append("(html.flag %s)" % pstr(an))
                else: al.append("(html.attr %s %s)" % (pstr(an), t.attr_value(av)))
            a = "(html.no-attrs)" if not al else al[0]
            for x in al[1:]: a = "(html.attrs+ %s %s)" % (a, x)
            if n["tag"] in VOID: return "(html.void %s %s)" % (pstr(n["tag"]), a)
            return "(html.el %s %s %s)" % (pstr(n["tag"]), a, cat_html([emit(x) for x in n["kids"]]))
        return cat_html([emit(x) for x in n["kids"]])
    body = emit(root)
    return body, t, None

def main():
    tpls = sys.argv[3:]
    if not tpls:
        for d in sorted(os.listdir(os.path.join(APP, "app/views"))):
            if "mailer" not in d: continue
            for f in sorted(os.listdir(os.path.join(APP, "app/views", d))):
                if f.endswith(".text.erb"): continue
                if f.endswith(".erb"): tpls.append(os.path.join(APP, "app/views", d, f))
    os.makedirs(OUT, exist_ok=True)
    shared = {"common": Cat("mail.common", "email_common"), "trial-common": Cat("mail.trial-common", "email_trial_common")}
    files, report, ok, holes_only, failed = [], [], 0, 0, 0
    for p in tpls:
        d, f = os.path.basename(os.path.dirname(p)), os.path.basename(p)
        base = f.split(".")[0].lstrip("_")
        short = {"postmark_transactional_mailer": "pm", "trial_campaign_mailer": "trial", "marketing_campaign_mailer": "mkt", "admin_mailer": "admin"}.get(d, d.replace("_mailer", ""))
        name = ident(short + "-" + base)
        own = Cat(name, "email_" + base)
        trial = own if d == "trial_campaign_mailer" else Cat(name + "-trial", "email_" + base.replace("_gym_contact", ""))
        cats = dict(shared, own=own, trial=trial)
        body, t, why = port(p, name, cats)
        rel = os.path.relpath(p, APP)
        if body is None:
            failed += 1; report.append("FAIL  %s: %s" % (rel, why)); continue
        fields = t.fields
        sig = "(loc (a %s.args))" % name if fields else "(loc)"
        src = ["; ported by tools/erb2pure.py from %s" % rel]
        for c in {id(own): own, id(trial): trial}.values(): src.append(c.pure())
        if fields: src.append("(rec %s.args %s)" % (name, " ".join("(%s %s)" % (k, v) for k, v in fields.items())))
        for h, why_ in t.holes:
            if h != "-": src.append("; %s: %s" % (h, why_.replace("\n", " ")))
        src.append("(def %s.html %s html\n  %s)" % (name, sig, body))
        dflt = {"bytes": '"x"', "int": "1", "html": "(html.empty)"}
        call = "(%s.html (i18n.code \"en\")%s)" % (name, " (new %s.args %s)" % (name, " ".join(dflt[v] for v in fields.values())) if fields else "")
        src.append("(test %s-renders (> (len (email.text-of %s)) 0))" % (name, call))
        open(os.path.join(OUT, name + ".pure"), "w").write("\n".join(x for x in src if x) + "\n")
        files.append(name + ".pure")
        real = [h for h in t.holes if h[0] != "-" or True]
        if not t.holes: ok += 1; report.append("ok    %s (%d fields)" % (rel, len(fields)))
        else:
            holes_only += 1
            report.append("args  %s: %s" % (rel, "; ".join("%s = %s" % (h, w[:80]) for h, w in t.holes)))
        for n in t.notes + own.notes: report.append("      note: " + n)
    shared_src = "".join(c.pure() for c in shared.values())
    open(os.path.join(OUT, "catalogs.pure"), "w").write("; ported by tools/erb2pure.py: strings the templates share\n" + shared_src)
    open(os.path.join(OUT, "load.txt"), "w").write(" ".join(["catalogs.pure"] + files) + "\n")
    summary = "%d templates: %d ported with only @variables as arguments, %d ported with Ruby left to the caller as arguments, %d not ported" % (len(tpls), ok, holes_only, failed)
    open(os.path.join(OUT, "report.txt"), "w").write(summary + "\n" + "\n".join(report) + "\n")
    print(summary)

main()
