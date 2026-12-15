#!/bin/sh
# Put a release in the content-addressed release store on S3 (docs/deploy-aws.md):
#   deploy/publish.sh RELEASE_DIR s3://BUCKET/PREFIX
# Every file of the release (server files and front-end files alike) is stored once under files/SHA256; a file that
# is already there (any earlier release had the same bytes) is not sent again, so a deploy uploads only the files it
# changed.  The manifest releases/VERSION lists "SHA256 PATH" for each file; VERSION is `pure version` of the .pure
# files, the same name the server reports on its health port and in pure-version.  Prints VERSION.
set -eu
rel=${1:?usage: publish.sh RELEASE_DIR s3://BUCKET/PREFIX}; S=${2:?usage: publish.sh RELEASE_DIR s3://BUCKET/PREFIX}; S=${S%/}
PURE=${PURE:-pure}; export AWS_PAGER=""
v=$(cd "$rel" && $PURE version *.pure)
man=$(mktemp); trap 'rm -f "$man"' EXIT
(cd "$rel" && find . -type f ! -path '*/.*' | sed 's|^\./||' | LC_ALL=C sort | while read -r f; do printf '%s %s\n' "$(sha256sum "$f" | cut -c1-64)" "$f"; done) > "$man"
b=${S#s3://}; bucket=${b%%/*}; pre=${b#"$bucket"}; pre=${pre#/}; [ -n "$pre" ] && pre="$pre/"
sent=0; kept=0
while read -r h f; do
  if aws s3api head-object --bucket "$bucket" --key "${pre}files/$h" >/dev/null 2>&1; then kept=$((kept + 1))
  else aws s3 cp --only-show-errors "$rel/$f" "$S/files/$h" >&2; sent=$((sent + 1)); fi
done < "$man"
aws s3 cp --only-show-errors "$man" "$S/releases/$v" >&2
echo "publish: $v: $sent files sent, $kept already stored" >&2
echo "$v"
