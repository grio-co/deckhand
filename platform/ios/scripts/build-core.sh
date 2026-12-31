#!/bin/bash
# Compiles the shared C++ core for iOS from the unmodified root CMakeLists.txt.
# Usage: build-core.sh sim|device  -> platform/ios/build/core-<slice>/ (static libs; see CORE_LIBS)
set -euo pipefail
cd "$(dirname "$0")/../../.."
slice=${1:-sim}
sdk=iphonesimulator; [ "$slice" = device ] && sdk=iphoneos
B="platform/ios/build/core-$slice"
OSSL=$(DECKHAND_OPENSSL_IOS=$sdk scripts/build-openssl.sh)  # the pinned version, static, for this slice
cmake -S . -B "$B" \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=$sdk -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 -DCMAKE_BUILD_TYPE=Release  -DOPENSSL_ROOT="$OSSL" -DDECKHAND_WITH_API=ON -DCMAKE_C_FLAGS="-x objective-c" -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
cmake --build "$B" -j "${DECKHAND_JOBS:-$(sysctl -n hw.ncpu)}" --target dh_app dh_platform dh_sqlcipher dh_plugins dh_video dh_capture dh_metadata
ls "$B"/libdh_app.a >/dev/null
cp "$OSSL/lib/libssl.a" "$OSSL/lib/libcrypto.a" "$B/"  # next to the core libraries, where Xcode looks
