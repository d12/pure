#!/bin/sh
# make foreign-check: Wycheproof vectors (C2SP, pinned below and hash-checked) against AWS-LC and the in-tree code.
# WYCHEPROOF_ZIP=FILE uses a copy already on disk.  Run from the repository root after the AWS-LC build.
set -e
VER=v0.0.0-20261129191721-c0cfeee06548
SHA=ce8054277dd0cedef84e3c06c46518fe1cd201a7783c440795d3b9fb374d7934
URL=https://proxy.golang.org/github.com/c2sp/wycheproof/@v/$VER.zip
D=build/wycheproof; mkdir -p $D
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
if [ ! -f $D/vectors.txt ]; then
  Z=${WYCHEPROOF_ZIP:-$D/wycheproof.zip}
  [ -f "$Z" ] || { echo "fetching Wycheproof $VER" >&2; curl -fsSL -o "$Z.part" "$URL"; mv "$Z.part" "$Z"; }
  got=$(sha "$Z"); [ "$got" = "$SHA" ] || { echo "Wycheproof zip $Z: sha256 $got, want $SHA" >&2; exit 1; }
  rm -rf $D/unz; mkdir -p $D/unz; unzip -q "$Z" -d $D/unz 'github.com/c2sp/wycheproof@*/testvectors_v1/*'
  python3 -I tests/wycheproof.py $D/unz/github.com/c2sp/wycheproof@$VER/testvectors_v1 > $D/vectors.txt; rm -rf $D/unz
fi
${CC:-cc} -O2 -w -Werror=implicit-function-declaration -Ibuild/aws-lc/host/include -o build/foreign-check tests/foreign-check.c build/aws-lc/host/libcrypto.a -lpthread
build/foreign-check $D/vectors.txt
