#!/bin/sh
# Install Pure on one AArch64 Linux node (docs/backup.md).  Run as root on the instance, from a checkout
# with build/pure-a64 (make arm64) and the program in APP_DIR: an app on the web framework whose entry is `main`.  Touches no cloud account.
set -eu
[ "$(id -u)" = 0 ] || { echo 'install.sh: run as root' >&2; exit 1; }
APP_DIR=${1:?usage: install.sh APP_DIR}
here=$(cd "$(dirname "$0")" && pwd)
id pure >/dev/null 2>&1 || useradd --system --home-dir /var/lib/pure --shell /usr/sbin/nologin pure
install -m 0755 "$here/../build/pure-a64" /usr/local/bin/pure
install -d -m 0755 /usr/local/share/doc/pure && install -m 0644 "$here"/../build/aws-lc-*/src/LICENSE /usr/local/share/doc/pure/AWS-LC-LICENSE # linked in (docs/foreign.md)
install -m 0755 "$here/pure-serve" /usr/local/bin/pure-serve
# the program lives in releases; /srv/pure/app is a link to the live one, which deploy.sh moves (docs/deploy.md)
install -d -o root -g root -m 0755 /srv/pure /srv/pure/releases
rel=/srv/pure/releases/initial; install -d -m 0755 "$rel"
install -m 0644 "$APP_DIR"/*.pure "$rel"/
install -m 0644 "$here/../lib/bytes.pure" "$here/../framework/http.pure" "$rel"/ # the web framework the entry runs on (docs/architecture.md)
[ -L /srv/pure/app ] || { [ -d /srv/pure/app ] && mv /srv/pure/app /srv/pure/app.old; ln -s "$rel" /srv/pure/app; }
install -d -m 0755 /etc/pure; [ -f /etc/pure/serve.env ] || printf 'PURE_WORKERS=%s\n' "$(nproc)" > /etc/pure/serve.env
# a listener that closes (a takeover, a stop) hands its queued connections to the other listeners on the port (Linux 5.14+)
printf 'net.ipv4.tcp_migrate_req = 1\nnet.core.somaxconn = 4096\n' > /etc/sysctl.d/90-pure.conf; sysctl -q --system || true
install -d -o pure -g pure -m 0750 /var/lib/pure /var/lib/pure/backups /var/cache/pure
install -m 0644 "$here/pure.service" "$here/pure-backup.service" "$here/pure-backup-ship.service" "$here/pure-backup.timer" /etc/systemd/system/
systemctl daemon-reload
systemctl enable --now pure.service pure-backup.timer
