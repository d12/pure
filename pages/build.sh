#!/bin/sh
# Builds the GitHub Pages demo at the root of this branch: index.html (the first step's view, rendered natively),
# todo.wasm and ui.js (the minified shim, the host folded in), from pages/todo.pure.  Run from the repository root
# after `make`.
set -e
F="lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/ui.pure framework/view.pure pages/todo.pure"
build/pure test $F >/dev/null
build/pure wasm $F -o todo.wasm --step td.main
build/pure run $F td.emit > index.html
cp framework/ui.min.js ui.js
rm -f wasm-host.js # folded into ui.js
cp pages/style.css style.css
touch .nojekyll
ls -l index.html todo.wasm ui.js style.css
