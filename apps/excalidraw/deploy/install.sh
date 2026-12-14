#!/bin/sh
# Pure Draw on one EC2 instance (apps/excalidraw/DEPLOY.md): Ubuntu 24.04, ARM64 (Graviton) or x86-64.  Run as root
# from a checkout of d12/pure:
#   sudo sh apps/excalidraw/deploy/install.sh DOMAIN [S3_BACKUP_URL]
#   DOMAIN          the name the site is served at (an A record to this instance's Elastic IP, or IP.sslip.io)
#   S3_BACKUP_URL   https://BUCKET.s3.REGION.amazonaws.com/PREFIX: backups ship there with the instance role's keys
# It builds Pure here (native: no cross toolchain), builds the app's files, installs the server as pure.service
# (deploy/pure.service: systemd, restarts, zero-downtime reloads), Caddy in front for HTTPS (Let's Encrypt, renewed by
# itself; WebSockets pass through), and the backup timer (deploy/pure-backup*.service).  Running it again is safe.
set -eu
[ "$(id -u)" = 0 ] || { echo 'install.sh: run as root (sudo)' >&2; exit 1; }
DOMAIN=${1:?usage: install.sh DOMAIN [S3_BACKUP_URL]}
S3=${2:-}
here=$(cd "$(dirname "$0")" && pwd); root=$(cd "$here/../../.." && pwd)
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q build-essential cmake unzip curl git netcat-openbsd gnupg
if ! apt-get install -y -q caddy; then # not in this release's archive: Caddy's own repository
  curl -1sLf https://dl.cloudsmith.io/public/caddy/stable/gpg.key | gpg --dearmor --yes -o /usr/share/keyrings/caddy-stable-archive-keyring.gpg
  curl -1sLf https://dl.cloudsmith.io/public/caddy/stable/debian.deb.txt > /etc/apt/sources.list.d/caddy-stable.list
  apt-get update -q && apt-get install -y -q caddy
fi
# 1. Pure itself (the first build fetches and builds AWS-LC: a few minutes on a small instance)
cd "$root"
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER" "$root" 2>/dev/null || true
make -j"$(nproc)"
install -m 0755 build/pure /usr/local/bin/pure
install -d -m 0755 /usr/local/share/doc/pure && install -m 0644 build/aws-lc-*/src/LICENSE /usr/local/share/doc/pure/AWS-LC-LICENSE
# 2. the server's user, directories, units (shared with every Pure node: deploy/)
id pure >/dev/null 2>&1 || useradd --system --home-dir /var/lib/pure --shell /usr/sbin/nologin pure
install -d -o pure -g pure -m 0750 /var/lib/pure /var/lib/pure/backups /var/cache/pure
install -d -m 0755 /srv/pure /srv/pure/releases /etc/pure
install -m 0755 "$here/pure-serve" /usr/local/bin/pure-serve
install -m 0644 "$root/deploy/pure.service" "$root/deploy/pure-backup.service" "$root/deploy/pure-backup-ship.service" "$root/deploy/pure-backup.timer" /etc/systemd/system/
[ -f /etc/pure/serve.env ] || printf 'PURE_WORKERS=%s\nPURE_PORT=8080\nPURE_HEALTH_PORT=8081\n' "$(nproc)" > /etc/pure/serve.env
if [ -n "$S3" ]; then printf 'PURE_BACKUP_URL=%s\n' "$S3" > /etc/pure/backup.env; fi
printf 'net.ipv4.tcp_migrate_req = 1\nnet.core.somaxconn = 4096\n' > /etc/sysctl.d/90-pure.conf; sysctl -q --system || true
# 3. the first release (the same steps as every later update)
sh "$here/release.sh"
# 4. HTTPS in front: Caddy gets and renews the certificate, and proxies HTTP and the room WebSockets to the server
sed "s/DOMAIN/$DOMAIN/" "$here/Caddyfile" > /etc/caddy/Caddyfile
systemctl daemon-reload
systemctl enable --now pure.service pure-backup.timer
systemctl enable caddy && systemctl restart caddy
echo "install.sh: Pure Draw is at https://$DOMAIN (health: printf '\\n' | nc -q1 127.0.0.1 8081)"
