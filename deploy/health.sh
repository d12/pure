#!/bin/sh
# Print this node's health line (docs/deploy.md): `ok pid ... version V ... swap ok ...`.
HP=$(sed -n 's/^PURE_HEALTH_PORT=//p' "${PURE_SERVE_ENV:-/etc/pure/serve.env}" 2>/dev/null || true)
printf '\n' | timeout 2 nc -N 127.0.0.1 "${HP:-8081}"
