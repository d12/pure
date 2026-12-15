#!/bin/sh
# Make the checkout's version of Pure Draw live (apps/excalidraw/DEPLOY.md), with no refused connections:
#   sudo sh apps/excalidraw/deploy/release.sh        (install.sh runs it once; update.sh after a git pull)
# The server's files, numbered in load order, and the page's files (apps/excalidraw/build.sh) go to
# /srv/pure/releases/VERSION; their tests must pass before anything running is touched.  /srv/pure/app then points
# at the release and deploy/activate.sh makes it live: a swap of the changed definitions in the running server, or a
# takeover (a new binary from update.sh, files added or removed), or back to the old release if neither comes up.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd); cd "$root"
PURE=${PURE:-/usr/local/bin/pure}
tmp=$(mktemp -d /srv/pure/releases/.new.XXXXXX)
n=10; for f in $(sh apps/excalidraw/build.sh --files); do cp "$f" "$tmp/$n-$(basename "$f")"; n=$((n + 1)); done
PURE=$PURE sh apps/excalidraw/build.sh "$tmp/ui" >/dev/null
chmod -R a+rX "$tmp"
v=$($PURE version "$tmp"/*.pure)
rel=/srv/pure/releases/$v
if [ -d "$rel" ]; then rm -rf "$tmp"; else mv "$tmp" "$rel"; fi
PURE_CACHE=off $PURE test "$rel"/*.pure >/dev/null || { echo "release: the tests of $v fail; nothing changed" >&2; exit 1; }
exec "$root/deploy/activate.sh" "$rel" # a swap in the running server, or a takeover (a new binary, files added), or back (docs/deploy-aws.md)
