#!/bin/sh
# Fetch, check and build AWS-LC, the vetted C library behind src/foreign.c (docs/foreign.md).
#   tools/aws-lc.sh TARGET OUTDIR      TARGET: host | a64 (aarch64-linux-gnu-gcc) | macos (zig cc, Apple silicon)
# The source is the Go module zip of the pinned release from proxy.golang.org (the same bytes the Go checksum
# database records for the tag), checked against the SHA-256 below before anything is unpacked.  Set
# AWSLC_ZIP=FILE to use a copy already on disk.  Output: OUTDIR/libcrypto.a, OUTDIR/libssl.a, OUTDIR/include.
set -e
VER=1.73.0
SHA=805ae24c67689de562f9cf44553386a475792c43edde0e1a0e6027ed3cf2f363
URL=https://proxy.golang.org/github.com/aws/aws-lc/@v/v$VER.zip
T=$1; OUT=$2; [ -n "$T" ] && [ -n "$OUT" ] || { echo "usage: tools/aws-lc.sh host|a64|macos OUTDIR" >&2; exit 2; }
ROOT=build/aws-lc-$VER; mkdir -p $ROOT
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
if [ ! -f $ROOT/src/CMakeLists.txt ]; then
  Z=${AWSLC_ZIP:-$ROOT/aws-lc.zip}
  if [ ! -f "$Z" ]; then echo "fetching AWS-LC $VER from $URL" >&2; curl -fsSL -o "$Z.part" "$URL"; mv "$Z.part" "$Z"; fi
  got=$(sha "$Z"); [ "$got" = "$SHA" ] || { echo "AWS-LC zip $Z: sha256 $got, want $SHA" >&2; exit 1; }
  ZA=$(cd "$(dirname "$Z")" && pwd)/$(basename "$Z"); rm -rf $ROOT/unz; mkdir -p $ROOT/unz; (cd $ROOT/unz && unzip -q "$ZA")
  chmod -R u+w $ROOT/unz; rm -rf $ROOT/src; mv "$ROOT/unz/github.com/aws/aws-lc@v$VER" $ROOT/src; rm -rf $ROOT/unz; [ -n "$AWSLC_ZIP" ] || rm -f "$Z"
fi
GEN=; command -v ninja >/dev/null && GEN=-GNinja
X=
case $T in
  host) ;;
  a64) X="-DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_C_COMPILER=${A64CC:-aarch64-linux-gnu-gcc} -DCMAKE_CXX_COMPILER=${A64CXX:-aarch64-linux-gnu-g++}" ;;
  macos) mkdir -p $ROOT/zig; Z=${ZIG:-zig}
    for t in cc c++; do printf '#!/bin/sh\nfor a; do shift; [ "$a" = -Wp,-U_FORTIFY_SOURCE ] || set -- "$@" "$a"; done\nexec %s %s -target aarch64-macos "$@"\n' "$Z" $t > $ROOT/zig/$t; done
    for t in ar ranlib; do printf '#!/bin/sh\nexec %s %s "$@"\n' "$Z" $t > $ROOT/zig/$t; done; chmod +x $ROOT/zig/*
    W=$PWD/$ROOT/zig; X="-DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 -DCMAKE_C_COMPILER=$W/cc -DCMAKE_CXX_COMPILER=$W/c++ -DCMAKE_AR=$W/ar -DCMAKE_RANLIB=$W/ranlib -DCMAKE_INSTALL_NAME_TOOL=/bin/true -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0 -DOPENSSL_NO_ASM=ON"
    # zig's Mach-O linker crashes on the full set of AWS-LC's assembly objects, so this cross build (a compile and link
    # check only: it cannot run here) uses the C fallbacks; a native build on the Mac uses the assembly.
    ;;
  *) echo "unknown target $T" >&2; exit 2 ;;
esac
B=$ROOT/build-$T; mkdir -p $B
# DISABLE_GO/PERL: the pregenerated assembly in generated-src is used, so neither tool is needed.
cmake -S $ROOT/src -B $B $GEN -DCMAKE_BUILD_TYPE=Release -DDISABLE_GO=ON -DDISABLE_PERL=ON -DBUILD_TESTING=OFF -DBUILD_TOOL=OFF -DBUILD_SHARED_LIBS=OFF -DDISABLE_CPU_JITTER_ENTROPY=ON -DCMAKE_C_FLAGS="-ffunction-sections -fdata-sections" -DCMAKE_CXX_FLAGS="-ffunction-sections -fdata-sections" $X >$B/cmake.log 2>&1 || { tail -20 $B/cmake.log >&2; exit 1; }
cmake --build $B --target crypto ssl >$B/build.log 2>&1 || { tail -30 $B/build.log >&2; exit 1; }
mkdir -p $OUT; cp $B/crypto/libcrypto.a $B/ssl/libssl.a $OUT/; rm -rf $OUT/include; cp -R $ROOT/src/include $OUT/include
