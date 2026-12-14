#!/bin/sh
# Install Pure on one AArch64 Linux node (docs/backup.md).  Run as root on the instance, from a checkout
# with build/pure-a64 (make arm64) and the program in APP_DIR: an app on the web framework whose entry is `main`.  Touches no cloud account.
set -eu
APP_DIR=${1:?usage: install.sh APP_DIR}
here=$(cd "$(dirname "$0")" && pwd)
id pure >/dev/null 2>&1 || useradd --system --home-dir /var/lib/pure --shell /usr/sbin/nologin pure
install -m 0755 "$here/../build/pure-a64" /usr/local/bin/pure
install -d -m 0755 /usr/local/share/doc/pure && install -m 0644 "$here"/../build/aws-lc-*/src/LICENSE /usr/local/share/doc/pure/AWS-LC-LICENSE # linked in (docs/foreign.md)
install -d -o root -g root -m 0755 /srv/pure/app
install -m 0644 "$APP_DIR"/*.pure /srv/pure/app/
install -m 0644 "$here/../lib/bytes.pure" "$here/../framework/http.pure" /srv/pure/app/ # the web framework the entry runs on (docs/architecture.md)
install -d -o pure -g pure -m 0750 /var/lib/pure /var/lib/pure/backups /var/cache/pure
install -m 0644 "$here/pure.service" "$here/pure-backup.service" "$here/pure-backup-ship.service" "$here/pure-backup.timer" /etc/systemd/system/
systemctl daemon-reload
systemctl enable --now pure.service pure-backup.timer
