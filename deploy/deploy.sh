#!/bin/sh
# Deploy a new version of the program on a node set up by install.sh (docs/deploy.md, docs/deploy-aws.md):
#   deploy/deploy.sh APP_DIR
# 1. The files go to /srv/pure/releases/VERSION (VERSION = pure version FILES, the hash of their contents) and are
#    checked: they load, type-check and their tests pass (pure test), before anything running is touched.
# 2. activate.sh makes it live: a swap of the changed definitions in the running server (milliseconds), or a takeover
#    when a swap cannot do it, and back to the previous release if neither comes up.
# Rolling back is deploy/rollback.sh: the previous release is still on disk and in the code cache.
set -eu
APP_DIR=${1:?usage: deploy.sh APP_DIR}
here=$(cd "$(dirname "$0")" && pwd)
PURE=${PURE:-/usr/local/bin/pure}
tmp=$(mktemp -d /srv/pure/releases/.new.XXXXXX)
install -m 0644 "$here/../lib/bytes.pure" "$here/../framework/http.pure" "$APP_DIR"/*.pure "$tmp"/; chmod 0755 "$tmp"
v=$(cd "$tmp" && $PURE version *.pure) # the files in the order the server loads them: its version
rel=/srv/pure/releases/$v
if [ -d "$rel" ]; then rm -rf "$tmp"; else mv "$tmp" "$rel"; fi
(cd "$rel" && PURE_CACHE=off $PURE test *.pure >/dev/null) || { echo "deploy: the tests of $v fail; nothing changed" >&2; exit 1; }
exec "$here/activate.sh" "$rel"
