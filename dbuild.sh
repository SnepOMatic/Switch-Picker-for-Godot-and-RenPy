#!/usr/bin/env bash
#
# dbuild.sh — one-command engine build inside a devkitPro Docker container.
# Call from WSL/Linux:
#
#   ./dbuild.sh                # build all engines
#   ./dbuild.sh godot4         # build only the named engine(s)
#   JOBS=4 ./dbuild.sh renpy
#
# It keeps a long-lived container ($CONTAINER) so the one-time dependency install
# (docker/provision.sh) is paid once; subsequent builds reuse it and are fast.
#
# Overrides (env vars):
#   IMAGE       devkitPro image to use     (default devkitpro/devkita64:latest)
#   CONTAINER   container name             (default switch-engines-build)
#   SRC_HOST    host path to your Source   (default /mnt/d/Source — WSL sees D: there)
#   JOBS        parallel jobs             (default 8)
#
# The source is mounted at /mnt/d/Source inside the container on purpose: that's the
# path the Ren'Py CMake build dir was configured with, so incremental builds line up.
# To rebuild the environment from scratch:  docker rm -f switch-engines-build

set -euo pipefail

IMAGE="${IMAGE:-devkitpro/devkita64:latest}"
CONTAINER="${CONTAINER:-switch-engines-build}"
SRC_HOST="${SRC_HOST:-/mnt/d/Source}"
MOUNT="/mnt/d/Source"
JOBS="${JOBS:-8}"

if ! command -v docker >/dev/null 2>&1; then
    echo "dbuild: docker not found on PATH" >&2
    exit 1
fi

# Create the container if absent, or start it if stopped.
if docker ps -a --format '{{.Names}}' | grep -qx "$CONTAINER"; then
    if ! docker ps --format '{{.Names}}' | grep -qx "$CONTAINER"; then
        echo "[dbuild] starting existing container '$CONTAINER'"
        docker start "$CONTAINER" >/dev/null
    fi
else
    echo "[dbuild] creating container '$CONTAINER' from $IMAGE"
    echo "         mount: $SRC_HOST -> $MOUNT"
    docker run -d --name "$CONTAINER" -v "${SRC_HOST}:${MOUNT}" "$IMAGE" sleep infinity >/dev/null
fi

echo "[dbuild] provisioning (first run installs deps; later runs are instant)"
docker exec "$CONTAINER" bash "$MOUNT/switch-picker/docker/provision.sh"

echo "[dbuild] building: ${*:-all engines}  (JOBS=$JOBS)"
docker exec -e JOBS="$JOBS" "$CONTAINER" bash -lc \
    "git config --global --add safe.directory '*'; cd '$MOUNT/switch-picker' && bash build_engines.sh $*"
