#!/bin/sh
# Builds the drawing app's files into DIR (default build/draw): the page's module, the shim, the stylesheet, the font.
#   sh apps/excalidraw/build.sh [DIR]
# then serve:  build/pure serve $(sh apps/excalidraw/build.sh --files) xv.main --frame live.framer --trap live.trap \
#                --push xv.push --db DB --files ui=DIR --port 8080
set -e
cd "$(dirname "$0")/../.."
SERVER_FILES="$(head -1 apps/excalidraw/server.pure | sed 's/; load: //') apps/excalidraw/server.pure"
if [ "$1" = "--files" ]; then echo "$SERVER_FILES"; exit 0; fi
STATIC=0; if [ "$1" = "--static" ]; then STATIC=1; shift; fi # front end only (GitHub Pages): index.html, no server
DIR=${1:-build/draw}
mkdir -p "$DIR"
APP_FILES="$(head -1 apps/excalidraw/app.pure | sed 's/; load: //') apps/excalidraw/app.pure"
${PURE:-build/pure} wasm $APP_FILES -o "$DIR/draw.wasm" --step xa.main --gzip
cp framework/ui.min.js "$DIR/ui.js"
cp framework/ui-x.min.js "$DIR/ui-x.js"
cp framework/ui-y.min.js "$DIR/ui-y.js"
cp framework/ui-net.min.js "$DIR/ui-net.js" # rooms (sockets)
cp apps/excalidraw/static/xd.css apps/excalidraw/static/Virgil.woff2 apps/excalidraw/static/favicon.svg "$DIR/"
if [ $STATIC = 1 ]; then
  ${PURE:-build/pure} run $(head -1 apps/excalidraw/static.pure | sed 's/; load: //') apps/excalidraw/static.pure xp.main > "$DIR/index.html"
  rm -f "$DIR/draw.wasm.gz" "$DIR/ui-net.js" # a static host compresses for itself; no rooms, so no sockets
fi
