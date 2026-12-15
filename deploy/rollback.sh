#!/bin/sh
# Go back to an earlier release on this node (docs/deploy-aws.md), as root:
#   deploy/rollback.sh            the release that was live before this one
#   deploy/rollback.sh VERSION    any release still in /srv/pure/releases (a prefix of its version is enough)
# A rollback is an activation like any other: a swap when the files are the same set, so it takes milliseconds, and
# compiles nothing (the code cache holds every definition that ran).  A release whose tables are older than the
# database's is refused by the server (the layouts differ): undo a migration with a new migration, not a rollback.
set -eu
here=$(cd "$(dirname "$0")" && pwd); R=${PURE_RELEASES:-/srv/pure/releases}; H=${PURE_HISTORY:-/srv/pure/history}
if [ $# -gt 0 ]; then set -- "$R/$1"*; [ -d "$1" ] || { echo "rollback: no release $1 in $R" >&2; exit 1; }; [ $# -eq 1 ] || { echo "rollback: $# releases match; give more digits" >&2; exit 1; }; exec "$here/activate.sh" "$1"; fi
cur=$(readlink "${PURE_APP_LINK:-/srv/pure/app}" || true); cur=${cur##*/}
prev=$(grep -v "^$cur\$" "$H" 2>/dev/null | tail -n 1 || true)
[ -n "$prev" ] || { echo "rollback: no earlier release in $H" >&2; exit 1; }
exec "$here/activate.sh" "$R/$prev"
