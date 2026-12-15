#!/bin/sh
# Bring a release from the S3 release store onto this node and make it live (docs/deploy-aws.md), as root:
#   deploy/fetch.sh s3://BUCKET/PREFIX [VERSION] [--stage]
# VERSION defaults to the store's `live` pointer (what a new instance of an Auto Scaling group runs at boot).  Only
# files this node has not stored yet are downloaded (/srv/pure/files/SHA256); the release directory is made of hard
# links to them and checked: its version must be VERSION.  Then activate.sh (a swap, or a takeover).  --stage stops
# before activating (a node that is not serving yet).
set -eu
S=${1:?usage: fetch.sh s3://BUCKET/PREFIX [VERSION] [--stage]}; S=${S%/}; shift
v=""; stage=0; for a in "$@"; do case "$a" in --stage) stage=1;; *) v=$a;; esac; done
here=$(cd "$(dirname "$0")" && pwd); PURE=${PURE:-/usr/local/bin/pure}; export AWS_PAGER=""
R=${PURE_RELEASES:-/srv/pure/releases}; F=${PURE_FILES:-/srv/pure/files}; mkdir -p "$R" "$F"
[ -n "$v" ] || v=$(aws s3 cp --only-show-errors "$S/live" - | tr -d ' \n')
case "$v" in *[!0-9a-f]*|"") echo "fetch: not a version: '$v'" >&2; exit 1;; esac
rel=$R/$v
if [ ! -d "$rel" ]; then
  man=$(mktemp); tmp=$(mktemp -d "$R/.new.XXXXXX"); trap 'rm -rf "$man" "$tmp"' EXIT
  aws s3 cp --only-show-errors "$S/releases/$v" "$man"
  got=0; had=0
  while read -r h f; do
    case "$h$f" in *..*|/*) echo "fetch: bad path in the manifest: $f" >&2; exit 1;; esac
    if [ ! -f "$F/$h" ]; then aws s3 cp --only-show-errors "$S/files/$h" "$F/.$h.part"
      [ "$(sha256sum "$F/.$h.part" | cut -c1-64)" = "$h" ] || { echo "fetch: files/$h does not hash to its name" >&2; exit 1; }
      chmod 0444 "$F/.$h.part"; mv "$F/.$h.part" "$F/$h"; got=$((got + 1)); else had=$((had + 1)); fi
    mkdir -p "$tmp/$(dirname "$f")"; ln "$F/$h" "$tmp/$f" 2>/dev/null || cp "$F/$h" "$tmp/$f"
  done < "$man"
  chmod -R a+rX "$tmp"
  w=$(cd "$tmp" && $PURE version *.pure); [ "$w" = "$v" ] || { echo "fetch: the files make version $w, not $v" >&2; exit 1; }
  mv "$tmp" "$rel"; echo "fetch: $v: $got files downloaded, $had already here" >&2
fi
[ $stage = 1 ] && { echo "fetch: $v staged in $rel"; exit 0; }
exec "$here/activate.sh" "$rel"
