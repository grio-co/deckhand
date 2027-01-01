# OpenSSL in DeckHand

DeckHand uses OpenSSL for the API server's TLS, the metadata lookup's HTTPS client, sync encryption (scrypt, AES-256-GCM)
and, on Linux and Windows, SQLCipher's crypto (on macOS and iOS SQLCipher uses CommonCrypto). Every platform links **one
pinned version, built from source as static libraries**:

| | |
|---|---|
| Pin | `scripts/openssl.env`: `OPENSSL_VERSION` and the `OPENSSL_SHA256` of its `.tar.gz` |
| Series | 3.5, long-term support: security fixes until 2030-04-08 |
| Source | the release tarball from GitHub (`openssl/openssl` releases), openssl.org as fallback, checked against the pinned SHA-256 before it is unpacked |
| Licence | Apache-2.0 (see THIRD-PARTY-NOTICES.md) |

## Where it is built

- **macOS:** `scripts/build-openssl.sh` builds `libssl.a` and `libcrypto.a` for `DECKHAND_EMBED_MIN_MACOS` (default 14.4,
  the minimum of Rig, which embeds DeckHand), so no object needs a newer macOS than that. `DECKHAND_OPENSSL_ARCHS="arm64 x86_64"`
  builds a universal copy with `lipo`. It prints the prefix; `scripts/build-macos.sh` and `scripts/build-embed.sh` pass it to
  CMake as `-DOPENSSL_ROOT=<prefix>`. A plain `cmake` configure needs the same:
  `cmake -S . -B build -DOPENSSL_ROOT="$(scripts/build-openssl.sh)"`.
- **Linux:** `scripts/build-linux.sh` runs the same script and configures with `-DOPENSSL_ROOT_DIR=<prefix>
  -DOPENSSL_USE_STATIC_LIBS=ON`. The Docker build keeps the result in the container (`/work/openssl`).
  `DECKHAND_SYSTEM_OPENSSL=1` links the distribution's OpenSSL instead (for distribution packages).
- **Windows (MinGW, Docker):** `scripts/windows/Dockerfile` cross-builds the version and checksum that
  `scripts/windows/docker-build.sh` reads from `scripts/openssl.env`; the image is rebuilt when the pin changes (image label
  `deckhand.openssl`).
- **Windows (MSVC, vcpkg):** `scripts/build-windows.ps1` takes vcpkg's `openssl` port, which is **not** pinned to this version;
  CMake prints a warning when the version differs. Use the Docker build for anything that ships.
- **iOS:** no OpenSSL (the API server is off; see the iOS branch).

Builds are cached in `DECKHAND_OPENSSL_CACHE` (default `build-deps/openssl` in the repository; on the Mac mini `build-deps`
points to `/Volumes/iGo360-Scratch/build/deckhand/deps`) as `<version>-<target>-<arch>/` and rebuilt only when the version,
target or architectures change. CMake warns when the OpenSSL it finds is not the pinned version.

## Trusted certificates

OpenSSL built from source has no certificate store. `src/metadata/https.cpp` loads trust anchors itself: on macOS the
system's root certificates from the Keychain (`SecTrustCopyAnchorCertificates`) plus `/etc/ssl/cert.pem`; on Linux the
distribution bundle (`/etc/ssl/certs/ca-certificates.crt` and friends); on Windows the `ROOT` system store. The API server
uses its own certificate and needs no trust store.

## Keeping it up to date (whoever maintains DeckHand)

1. Watch OpenSSL's security advisories: <https://openssl-library.org/news/vulnerabilities/> and the
   `openssl-announce` mailing list (releases that fix high or critical issues are usually announced there a few days ahead).
2. When a 3.5.x release comes out, update `scripts/openssl.env`: the new `OPENSSL_VERSION`, and `OPENSSL_SHA256` from the
   `.tar.gz.sha256` file published beside the tarball (check that the GitHub release and openssl.org agree).
3. Build and test on each platform: `scripts/build-macos.sh` + `ctest`, `scripts/linux/docker-build.sh`,
   `scripts/windows/docker-build.sh` (rebuilds its image), then `scripts/build-embed.sh` and tell Rig's maintainer, because Rig
   links the embed libraries.
4. Note the version in CHANGELOG.md. Before 2030-04-08 move to the next LTS series and update this page.

iOS builds the same pin: `platform/ios/scripts/build-core.sh` runs the script with `DECKHAND_OPENSSL_IOS` set.
