#!/bin/sh
# Make the checkout's version of Pure Draw live (apps/excalidraw/DEPLOY.md), with no refused connections:
#   sudo sh apps/excalidraw/deploy/release.sh        (install.sh runs it once; update.sh after a git pull)
# The server's files, numbered in load order, and the page's files (apps/excalidraw/build.sh) go to
# /srv/pure/releases/VERSION; their tests must pass before anything running is touched.  /srv/pure/app then points
# at the release and `systemctl reload pure` starts the new server beside the old (pure serve --takeover).  The health
# port must report the new version within 30 s, or the link goes back and the old version is started again.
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
prev=$(readlink /srv/pure/app || true)
ln -sfn "$rel" /srv/pure/app.new && mv -T /srv/pure/app.new /srv/pure/app
if [ -z "$prev" ] || ! systemctl is-active -q pure; then echo "release: $v ready"; exit 0; fi
[ "$prev" = "$rel" ] && { echo "release: $v is already live"; exit 0; }
HP=$(sed -n 's/^PURE_HEALTH_PORT=//p' /etc/pure/serve.env); HP=${HP:-8081}
health() { for i in $(seq 1 60); do h=$(printf '\n' | timeout 2 nc -q1 127.0.0.1 "$HP" 2>/dev/null || true); case "$h" in ok*"version $1"*) return 0;; esac; sleep 0.5; done; return 1; }
if systemctl reload pure && health "$v"; then echo "release: $v is live (was ${prev##*/})"; exit 0; fi
echo "release: $v did not come up; going back to ${prev##*/}" >&2
ln -sfn "$prev" /srv/pure/app.new && mv -T /srv/pure/app.new /srv/pure/app
systemctl reload pure || systemctl restart pure
exit 1
