#!/bin/sh
# Builds the pinned OpenSSL (scripts/openssl.env) as static libraries and prints the install prefix on stdout.
# Everything else (progress, errors) goes to stderr, so callers can write:  OSSL=$(scripts/build-openssl.sh)
#
# macOS: built for DECKHAND_EMBED_MIN_MACOS (default 14.4, the minimum of the host app that embeds DeckHand) so that no
#        object in the app or the embed library needs a newer macOS than that. DECKHAND_OPENSSL_ARCHS="arm64 x86_64"
#        builds both and joins them with lipo (default: this machine's architecture).
# iOS:   DECKHAND_OPENSSL_IOS=iphonesimulator|iphoneos (arm64, minimum 17.0).
# Linux: built for this machine's architecture (used by scripts/build-linux.sh and the Linux container).
# Windows is cross-built in scripts/windows/Dockerfile from the same pin.
#
# Results are cached in DECKHAND_OPENSSL_CACHE (default: build-deps/openssl in the repository) as
# <version>-<target>-<arch>/ and rebuilt only when the version, target or architectures change. The downloaded tarball
# is checked against the SHA-256 pinned in scripts/openssl.env before anything is extracted.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck disable=SC1091
. "$ROOT/scripts/openssl.env"
CACHE=${DECKHAND_OPENSSL_CACHE:-$ROOT/build-deps/openssl}
mkdir -p "$CACHE"
CACHE=$(cd -P "$CACHE" && pwd)  # the real folder, so the prefix is the same from every checkout or symlink
V=$OPENSSL_VERSION

log() { echo "build-openssl: $*" >&2; }
die() { log "error: $*"; exit 1; }

case $(uname -s)${DECKHAND_OPENSSL_IOS:+-ios} in
  Darwin-ios)
    OS=ios
    MIN=17.0
    ARCHS=arm64
    case $DECKHAND_OPENSSL_IOS in iphonesimulator | iphoneos) ;; *) die "DECKHAND_OPENSSL_IOS must be iphonesimulator or iphoneos" ;; esac
    TARGET=$DECKHAND_OPENSSL_IOS$MIN
    ;;
  Darwin)
    OS=macos
    MIN=${DECKHAND_EMBED_MIN_MACOS:-14.4}
    ARCHS=${DECKHAND_OPENSSL_ARCHS:-$(uname -m)}
    TARGET=macos$MIN
    ;;
  Linux)
    OS=linux
    ARCHS=$(uname -m)
    TARGET=linux
    ;;
  *) die "unsupported system $(uname -s) (Windows: scripts/windows/Dockerfile or scripts/build-windows.ps1)" ;;
esac
NARCH=$(echo "$ARCHS" | wc -w | tr -d ' ')
if [ "$NARCH" -gt 1 ]; then ARCHTAG=universal; else ARCHTAG=$ARCHS; fi
PREFIX="$CACHE/$V-$TARGET-$ARCHTAG"
STAMP="$PREFIX/.deckhand-openssl"
WANT="version=$V sha256=$OPENSSL_SHA256 target=$TARGET archs=$ARCHS"

if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$WANT" ] && [ -f "$PREFIX/lib/libssl.a" ] && [ -f "$PREFIX/lib/libcrypto.a" ]; then
  echo "$PREFIX"
  exit 0
fi

sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
jobs() { getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4; }

mkdir -p "$CACHE/src"
TARBALL="$CACHE/src/openssl-$V.tar.gz"
if [ ! -f "$TARBALL" ] || [ "$(sha256 "$TARBALL")" != "$OPENSSL_SHA256" ]; then
  log "downloading OpenSSL $V"
  rm -f "$TARBALL.part"
  curl -fsSL --retry 3 -o "$TARBALL.part" "https://github.com/openssl/openssl/releases/download/openssl-$V/openssl-$V.tar.gz" ||
    curl -fsSL --retry 3 -o "$TARBALL.part" "https://www.openssl.org/source/openssl-$V.tar.gz" ||
    die "download failed"
  GOT=$(sha256 "$TARBALL.part")
  [ "$GOT" = "$OPENSSL_SHA256" ] || { rm -f "$TARBALL.part"; die "checksum mismatch for openssl-$V.tar.gz: $GOT"; }
  mv "$TARBALL.part" "$TARBALL"
fi

WORK=$(mktemp -d "$CACHE/work.XXXXXX")
trap 'rm -rf "$WORK"' EXIT INT TERM
# Options: static only, no command-line tool, tests or docs; providers linked into libcrypto (no loadable modules).
OPTS="no-shared no-module no-tests no-apps no-docs"

build_one() {  # $1 = arch, $2 = staging folder (files land there as if installed in $PREFIX)
  arch=$1
  dest=$2
  case "$OS-$arch" in
    macos-arm64) conf=darwin64-arm64-cc ;;
    ios-arm64) if [ "$DECKHAND_OPENSSL_IOS" = iphoneos ]; then conf=ios64-xcrun; else conf=iossimulator-arm64-xcrun; fi ;;
    macos-x86_64) conf=darwin64-x86_64-cc ;;
    linux-x86_64) conf=linux-x86_64 ;;
    linux-aarch64 | linux-arm64) conf=linux-aarch64 ;;
    *) die "unsupported architecture $arch on $OS" ;;
  esac
  log "building OpenSSL $V for $TARGET $arch (a few minutes)"
  src="$WORK/src-$arch"
  mkdir -p "$src"
  tar -xzf "$TARBALL" -C "$src" --strip-components=1
  (
    cd "$src"
    if [ "$OS" = macos ]; then
      export MACOSX_DEPLOYMENT_TARGET="$MIN"
      # shellcheck disable=SC2086
      ./Configure "$conf" $OPTS --prefix="$PREFIX" --libdir=lib -mmacosx-version-min="$MIN"
    elif [ "$OS" = ios ]; then
      if [ "$DECKHAND_OPENSSL_IOS" = iphoneos ]; then minflag=-miphoneos-version-min; else minflag=-mios-simulator-version-min; fi
      # shellcheck disable=SC2086
      ./Configure "$conf" $OPTS --prefix="$PREFIX" --libdir=lib "$minflag=$MIN"
    else
      # shellcheck disable=SC2086
      ./Configure "$conf" $OPTS --prefix="$PREFIX" --libdir=lib
    fi
    make -j"$(jobs)" build_libs
    make install_dev DESTDIR="$WORK/dest-$arch"
    mkdir -p "$dest"
    cp -R "$WORK/dest-$arch$PREFIX/." "$dest/"
  ) >"$WORK/build-$arch.log" 2>&1 || { tail -30 "$WORK/build-$arch.log" >&2; die "build failed for $arch"; }
}

STAGE="$WORK/stage"
if [ "$NARCH" -gt 1 ]; then
  for a in $ARCHS; do build_one "$a" "$WORK/inst-$a"; done
  first=$(echo "$ARCHS" | cut -d' ' -f1)
  mkdir -p "$STAGE/lib"
  cp -R "$WORK/inst-$first/include" "$STAGE/"
  for lib in libssl.a libcrypto.a; do
    set --
    for a in $ARCHS; do set -- "$@" "$WORK/inst-$a/lib/$lib"; done
    lipo -create "$@" -output "$STAGE/lib/$lib"
  done
  # Headers are generated per architecture; configuration.h differs. Keep each one and pick by architecture.
  for a in $ARCHS; do cp "$WORK/inst-$a/include/openssl/configuration.h" "$STAGE/include/openssl/configuration-$a.h"; done
  {
    echo "/* DeckHand universal OpenSSL: per-architecture configuration (scripts/build-openssl.sh) */"
    for a in $ARCHS; do
      case $a in arm64) m=__aarch64__ ;; x86_64) m=__x86_64__ ;; esac
      echo "#if defined($m)"
      echo "#include \"configuration-$a.h\""
      echo "#endif"
    done
  } >"$STAGE/include/openssl/configuration.h"
else
  build_one "$ARCHS" "$STAGE"
fi
# Default certificate paths (OPENSSLDIR) are never used: DeckHand loads trust anchors itself (src/metadata/https.cpp).
echo "$WANT" >"$STAGE/.deckhand-openssl"
rm -rf "$PREFIX"
mv "$STAGE" "$PREFIX"
log "OpenSSL $V ready: $PREFIX"
echo "$PREFIX"
