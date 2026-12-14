#!/bin/sh
# Deploy the newest Pure Draw: pull, rebuild Pure, release (apps/excalidraw/DEPLOY.md).
#   sudo sh apps/excalidraw/deploy/update.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd); cd "$root"
git pull --ff-only
make -j"$(nproc)"
# a new binary must be in place before the takeover: the running server keeps its own copy (the old inode)
install -m 0755 build/pure /usr/local/bin/pure.new && mv /usr/local/bin/pure.new /usr/local/bin/pure
sh "$here/release.sh"
