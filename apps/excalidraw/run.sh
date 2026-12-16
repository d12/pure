#!/bin/sh
# Runs Pure Draw locally: builds the browser files, then serves the page, the files and live rooms with the database
# on disk.  Open the printed address, press Share, and open the room's link in more tabs or browsers to draw together.
#   sh apps/excalidraw/run.sh [PORT]            (or: make draw PORT=8080)
# The drawing database lives in build/draw-db (DB=DIR moves it, so a fresh DIR starts empty); ^C stops the server.
set -e
cd "$(dirname "$0")/../.."
PURE=${PURE:-build/pure}
[ -x "$PURE" ] || make
PORT=${1:-${PORT:-8080}}
DIR=${DIR:-build/draw}
DB=${DB:-build/draw-db}
PURE=$PURE sh apps/excalidraw/build.sh "$DIR"
mkdir -p "$DB"
echo "Pure Draw: http://localhost:$PORT/  (press Share for a room link; open it in other tabs to draw together)"
echo "database: $DB   stop: ^C"
exec "$PURE" serve $(sh apps/excalidraw/build.sh --files) xv.main --frame live.framer --trap live.trap --push xv.push \
  --db "$DB" --files "ui=$DIR" --port "$PORT"
