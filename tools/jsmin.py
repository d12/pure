#!/usr/bin/env python3
"""Shrinks a JavaScript file for serving: drops comments, indentation and the spaces that no token needs, and keeps
line breaks (so automatic semicolon insertion reads the code as before).  Strings are copied as they are.  It
refuses a regular-expression literal or a template literal rather than guess where one ends.

    python3 tools/jsmin.py framework/ui.js > framework/ui.min.js   (generated: never edit ui.min.js)
"""
import sys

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

if __name__ == "__main__":
    sys.stdout.write(minify(open(sys.argv[1]).read()))
