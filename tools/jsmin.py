#!/usr/bin/env python3
"""Shrinks a JavaScript file for serving: drops comments, indentation and the spaces that no token needs, and keeps
line breaks (so automatic semicolon insertion reads the code as before).  Strings are copied as they are.  It
refuses a regular-expression literal or a template literal rather than guess where one ends.

    python3 tools/jsmin.py framework/ui.js ./wasm-host.js=src/wasm-host.js > framework/ui.min.js   (generated: never edit)

Each SPEC=FILE folds FILE in place of the line that imports from SPEC, its exports made plain declarations, so the
served copy is one request.  The names FILE declares must not clash with the importer's (refused if one does).
"""
import re, sys

def minify(src):
    out, i, n = [], 0, len(src)
    word = lambda c: c.isalnum() or c in "_$"
    gap = [False]  # whitespace or a comment came before this token in the source
    def emit(tok):
        if out and word(out[-1][-1]) and word(tok[0]): out.append(" ")
        elif gap[0] and out and out[-1][-1] in "+-" and tok[0] == out[-1][-1]: out.append(" ")  # a + +b stays apart; a++ stays one
        gap[0] = False; out.append(tok)
    while i < n:
        c = src[i]
        if c == "/" and src.startswith("//", i):
            i = src.find("\n", i); i = n if i < 0 else i; gap[0] = True
        elif c == "/" and src.startswith("/*", i):
            i = src.index("*/", i) + 2; gap[0] = True
        elif c in "\"'":
            j = i + 1
            while src[j] != c:
                if src[j] == "\\": j += 1
                if src[j] == "\n": raise SystemExit("jsmin: newline in a string")
                j += 1
            emit(src[i:j + 1]); i = j + 1
        elif c == "`": raise SystemExit("jsmin: template literals are not supported")
        elif c == "\n":
            if out and out[-1] != "\n": out.append("\n")
            i += 1; gap[0] = True
        elif c.isspace(): i += 1; gap[0] = True
        elif c == "/":
            prev = next((t for t in reversed(out) if t != "\n"), "")
            if not prev or prev[-1] in "(,=:[!&|?{};+-*%<>~^" or prev in ("return", "typeof"):
                raise SystemExit("jsmin: a regular expression literal is not supported")
            emit("/"); i += 1
        elif word(c):
            j = i
            while j < n and word(src[j]): j += 1
            emit(src[i:j]); i = j
        else: emit(c); i += 1
    s = "".join(out).strip("\n") + "\n"
    return s.replace(" \n", "\n")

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
