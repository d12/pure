#!/bin/sh
# Make a staged release live on this node (docs/deploy-aws.md), as root:
#   deploy/activate.sh /srv/pure/releases/VERSION
# 1. /srv/pure/app points at the release (one rename).
# 2. The same set of files as the live release: SIGHUP to the server (pure serve --swap).  Every worker applies the
#    changed definitions between two calls; the health port says `swap ok` with the new version within milliseconds.
#    No new process, no connection moves, and the code cache already holds any version that ran before (a rollback).
# 3. Files added or removed, a new pure binary installed since the server started, a swap the server refused (a changed table layout, a record the host binds, a codec), or
#    PURE_SWAPS_PER_RESTART swaps since the last start (the code region only grows): `systemctl reload pure`, a
#    takeover (a new server beside the old, ~60 ms, docs/deploy.md).
# 4. Neither came up: the link goes back to the previous release and the server is told again.
# Table layout changes need `pure migrate` before this (docs/tables.md, docs/db-server.md); the takeover refuses them.
set -eu
rel=${1:?usage: activate.sh RELEASE_DIR}; rel=$(cd "$rel" && pwd)
PURE=${PURE:-/usr/local/bin/pure}; ENV=${PURE_SERVE_ENV:-/etc/pure/serve.env}; APP=${PURE_APP_LINK:-/srv/pure/app}
HP=$(sed -n 's/^PURE_HEALTH_PORT=//p' "$ENV" 2>/dev/null || true); HP=${HP:-8081}
PIDF=${PURE_PID_FILE:-/var/lib/pure/serve.pid}; MAXSW=${PURE_SWAPS_PER_RESTART:-100}
v=$(cd "$rel" && $PURE version *.pure)
HIST=${PURE_HISTORY:-/srv/pure/history}
live() { grep -v "^$1\$" "$HIST" 2>/dev/null > "$HIST.new" || true; echo "$1" >> "$HIST.new"; mv "$HIST.new" "$HIST"; } # the releases that were live, oldest first
health_line() { printf '\n' | timeout 2 nc -N 127.0.0.1 "$HP" 2>/dev/null || true; }
# wait up to $2 tenths of a second for "version $1" and, under --swap, "swap ok" (`swap rejected` ends the wait)
wait_for() { i=0; while [ $i -lt "$2" ]; do h=$(health_line)
    case "$h" in ok*"version $1"*"swap ok"*) return 0;; ok*"version $1"*) case "$h" in *" swap "*) ;; *) return 0;; esac;; *"swap rejected"*) return 2;; esac
    i=$((i + 1)); sleep 0.1; done; return 1; }
names() { (cd "$1" && ls *.pure) | tr '\n' ' '; }
point() { ln -sfn "$1" "$APP.new" && mv -T "$APP.new" "$APP"; }
prev=$(readlink "$APP" || true)
[ "$prev" = "$rel" ] && { echo "activate: $v is already live"; exit 0; }
[ -n "$prev" ] && ! grep -qx "${prev##*/}" "$HIST" 2>/dev/null && live "${prev##*/}" # a node installed before the history
h=$(health_line)
point "$rel"
case "$h" in ok*) ;; *) echo "activate: no server answers on :$HP; $v is staged and starts with the server"; exit 0;; esac
mode=takeover; why="the set of files changed"
if [ -n "$prev" ] && [ "$(names "$prev")" = "$(names "$rel")" ]; then mode=swap; why=""; fi
case "$h" in *" swap "*) ;; *) [ $mode = swap ] && { mode=takeover; why="the server runs without --swap"; };; esac
exe=$(readlink "/proc/$(cat "$PIDF" 2>/dev/null)/exe" 2>/dev/null || true)
case "$exe" in *" (deleted)") [ $mode = swap ] && { mode=takeover; why="pure itself was replaced (a new binary needs a new process)"; };; esac
r=$(printf '%s' "$h" | sed -n 's/.* reloads \([0-9]*\).*/\1/p'); [ $mode = swap ] && [ "${r:-0}" -ge "$MAXSW" ] && { mode=takeover; why="$r swaps since the server started"; }
t0=$(date +%s%N)
if [ $mode = swap ]; then
  kill -HUP "$(cat "$PIDF")"
  if wait_for "$v" 50; then live "${rel##*/}"; echo "activate: $v is live by swap in $(( ($(date +%s%N) - t0) / 1000000 )) ms (was ${prev##*/})"; exit 0; fi
  why="the swap was refused: $(health_line | sed -n 's/.*\(disk-rejected\).*/\1/p') (journalctl -u pure says why)"; t0=$(date +%s%N)
fi
echo "activate: $why; restarting by takeover" >&2
if systemctl reload pure && wait_for "$v" 300; then live "${rel##*/}"; echo "activate: $v is live by takeover in $(( ($(date +%s%N) - t0) / 1000000 )) ms (was ${prev##*/})"; exit 0; fi
echo "activate: $v did not come up; going back to ${prev##*/}" >&2
[ -n "$prev" ] && point "$prev"
case "$(health_line)" in *" swap "*) kill -HUP "$(cat "$PIDF")" 2>/dev/null || true;; esac
case "$(health_line)" in ok*) ;; *) systemctl reload pure || systemctl restart pure;; esac
exit 1
