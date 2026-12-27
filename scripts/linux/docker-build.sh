#!/bin/sh
# Builds the Linux image, copies the source tree into a persistent build container, then builds, runs the
# tests and the shell smoke test there. The tree is copied (not bind-mounted) so this also works when the
# Docker daemon runs in a VM or on another host.
#
# Usage: scripts/linux/docker-build.sh [--rebuild-image] [--no-smoke]
#   DECKHAND_SRC   tree to build (default: this repository)
#   DECKHAND_OUT   where artefacts (shell.png, logs) are copied (default: build-linux-artifacts/ in the repo)
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=${DECKHAND_SRC:-$ROOT}
OUT=${DECKHAND_OUT:-$ROOT/build-linux-artifacts}
IMAGE=deckhand-linux-build
CONTAINER=deckhand-linux-build
SMOKE=1
REBUILD=0
for a in "$@"; do
  case $a in
    --rebuild-image) REBUILD=1 ;;
    --no-smoke) SMOKE=0 ;;
    *) echo "usage: $0 [--rebuild-image] [--no-smoke]" >&2; exit 2 ;;
  esac
done

# The build targets x86-64 Linux (the tested and packaged architecture, as in CI). Docker on Apple silicon runs it
# emulated; DECKHAND_DOCKER_PLATFORM=linux/arm64 builds natively for arm64 instead.
PLATFORM=${DECKHAND_DOCKER_PLATFORM:-linux/amd64}
ARCH=${PLATFORM#linux/}
if [ "$REBUILD" = 0 ] && docker image inspect $IMAGE >/dev/null 2>&1 &&
   [ "$(docker image inspect -f '{{.Architecture}}' $IMAGE)" != "$ARCH" ]; then
  REBUILD=1  # an image for another architecture
fi
if [ "$REBUILD" = 1 ] || ! docker image inspect $IMAGE >/dev/null 2>&1; then
  docker build --platform "$PLATFORM" -t $IMAGE "$ROOT/scripts/linux"
  docker rm -f $CONTAINER >/dev/null 2>&1 || true
fi
# A container made from an older image would keep the old toolchain: recreate it when the image changed.
if docker container inspect $CONTAINER >/dev/null 2>&1 &&
   [ "$(docker container inspect -f '{{.Image}}' $CONTAINER)" != "$(docker image inspect -f '{{.Id}}' $IMAGE)" ]; then
  docker rm -f $CONTAINER >/dev/null
fi
if ! docker container inspect $CONTAINER >/dev/null 2>&1; then
  # --shm-size: the engine process keeps decoded tracks in /dev/shm (about 21 MB per minute of audio); Docker's
  # default of 64 MB is too small for the engine IPC test. /dev/snd gives the MIDI test a real ALSA sequencer when the Docker host has one; optional.
  docker rm -f $CONTAINER >/dev/null 2>&1 || true
  # Docker Desktop on macOS has no /dev/snd: the failed run leaves a created container behind, so remove it first.
  docker run -d --platform "$PLATFORM" --name $CONTAINER --init --shm-size=1g --device /dev/snd $IMAGE sleep infinity >/dev/null 2>&1 ||
    { docker rm -f $CONTAINER >/dev/null 2>&1 || true
      docker run -d --platform "$PLATFORM" --name $CONTAINER --init --shm-size=1g $IMAGE sleep infinity >/dev/null; }
fi
docker start $CONTAINER >/dev/null

# Source goes to /work/src, build output stays in the container at /work/build (kept between runs).
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
rsync -a --exclude='/.git' --exclude='/build*' --exclude='*.o' "$SRC"/ "$TMP"/
COPYFILE_DISABLE=1 tar -C "$TMP" -cf - . |
  docker exec -i $CONTAINER sh -c 'rm -rf /work/src && mkdir -p /work/src && tar -x -C /work/src 2>/dev/null'

# The pinned OpenSSL is built once per container into /work/openssl (scripts/build-openssl.sh; /work/src is replaced each run).
docker exec -e BUILD_DIR=/work/build -e DECKHAND_OPENSSL_CACHE=/work/openssl $CONTAINER sh -c 'cd /work/src && scripts/build-linux.sh --test'
if [ "$SMOKE" = 1 ]; then
  docker exec $CONTAINER sh -c 'rm -rf /work/out && /work/src/scripts/linux/smoke.sh /work/build /work/out'
  mkdir -p "$OUT"
  docker exec $CONTAINER sh -c '/work/src/scripts/linux/engine-check.sh /work/build /work/out'
  docker exec $CONTAINER sh -c '/work/src/scripts/linux/package.sh /work/build /work/out'
  docker cp $CONTAINER:/work/out/. "$OUT/"
  echo "artefacts in $OUT"
fi
