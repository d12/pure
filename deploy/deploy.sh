#!/bin/sh
# Deploy a new version of the program on a node set up by install.sh (docs/deploy.md), with no refused connections:
#   deploy/deploy.sh APP_DIR
# 1. The files go to /srv/pure/releases/VERSION (VERSION = pure version FILES) and are checked: they load, type-check
#    and their tests pass (pure test), before anything running is touched.
# 2. /srv/pure/app points at the release; `systemctl reload pure` starts the new server beside the old (--takeover).
# 3. The health port must say "ok" within 30 s; otherwise the link goes back to the previous release and the old
#    version is started again.  Table layout changes need `pure migrate` first (docs/tables.md): a takeover whose
#    program does not match the database stops at startup and is rolled back here.
set -eu
APP_DIR=${1:?usage: deploy.sh APP_DIR}
here=$(cd "$(dirname "$0")" && pwd)
HP=${PURE_HEALTH_PORT:-8081}
tmp=$(mktemp -d /srv/pure/releases/.new.XXXXXX)
install -m 0644 "$here/../lib/bytes.pure" "$here/../framework/http.pure" "$APP_DIR"/*.pure "$tmp"/; chmod 0755 "$tmp"
v=$(/usr/local/bin/pure version "$tmp"/*.pure) # the files in the order the server loads them: its version
rel=/srv/pure/releases/$v
if [ -d "$rel" ]; then rm -rf "$tmp"; else mv "$tmp" "$rel"; fi
PURE_CACHE=off /usr/local/bin/pure test "$rel"/*.pure >/dev/null || { echo "deploy: the tests of $v fail; nothing changed" >&2; exit 1; }
prev=$(readlink /srv/pure/app || true)
[ "$prev" = "$rel" ] && { echo "deploy: $v is already live"; exit 0; }
ln -sfn "$rel" /srv/pure/app.new && mv -T /srv/pure/app.new /srv/pure/app
health() { for i in $(seq 1 60); do h=$(printf '\n' | timeout 2 nc -q1 127.0.0.1 "$HP" 2>/dev/null || true); case "$h" in ok*"version $1"*) return 0;; esac; sleep 0.5; done; return 1; }
if systemctl reload pure && health "$v"; then echo "deploy: $v is live (was ${prev##*/})"; exit 0; fi
echo "deploy: $v did not come up; going back to ${prev##*/}" >&2
[ -n "$prev" ] && ln -sfn "$prev" /srv/pure/app.new && mv -T /srv/pure/app.new /srv/pure/app
systemctl reload pure || systemctl restart pure
exit 1
