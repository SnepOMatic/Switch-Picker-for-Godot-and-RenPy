#!/usr/bin/env bash
#
# provision.sh — install the Switch build dependencies for the engine loaders into
# this devkitPro container. Run once per container; a marker makes repeat runs instant.
#
# We do NOT run RenpySwitch/setup.bash here: that installs a *host* python3.13 for the
# full Cython build, which isn't in Debian's apt (the devkitPro image is Debian 12) and
# isn't needed anyway — build_engines.sh does the QUICK Ren'Py recompile (cmake + make +
# elf2nro), which only needs the Switch portlibs it links against plus PyNX's libpython.
#
# Prerequisite: RenpySwitch must have been fully built once (build.bash, in WSL) so its
# CMake build/ dir and assembled romfs exist on the mounted tree, and PyNX must be built
# (this script copies libpython3.13.a + headers from it). The full Cython build still
# belongs in WSL; Docker here only relinks the C loader.

set -euo pipefail

export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
SRC="${SRC:-/mnt/d/Source}"
MARKER=/opt/.switch_engines_provisioned

if [ -f "$MARKER" ]; then
    echo "[provision] already provisioned — skipping (delete $MARKER to force)."
    exit 0
fi

echo "[provision] refreshing package db"
dkp-pacman -Sy --noconfirm || true

# Switch portlibs for Ren'Py (SDL2 stack, mesa/GL, freetype, ffmpeg, ...) and Godot
# (bulletphysics, theora, mbedtls, ...). pacman pulls transitive deps automatically.
# Installed one-by-one so a single renamed/missing package can't abort the whole set.
echo "[provision] installing Switch portlibs"
PKGS="
  switch-pkg-config switch-mesa
  switch-sdl2 switch-sdl2_image switch-sdl2_mixer switch-sdl2_ttf switch-sdl2_gfx
  switch-freetype switch-harfbuzz switch-bzip2 switch-zlib
  switch-libpng switch-libjpeg-turbo switch-libwebp switch-ffmpeg
  switch-bulletphysics switch-libtheora switch-libpcre2 switch-opusfile
  switch-mbedtls switch-libvpx switch-miniupnpc switch-libzstd switch-wslay
  switch-curl
"
for p in $PKGS; do
    dkp-pacman -S --needed --noconfirm "$p" || echo "[provision] WARN: could not install $p"
done

# libfribidi: Ren'Py's setup.bash uses a specific prebuilt package (the repo one has
# been problematic). Match that, but only if fribidi isn't already present.
if ! dkp-pacman -Qi switch-libfribidi >/dev/null 2>&1; then
    echo "[provision] installing switch-libfribidi (prebuilt)"
    if ! command -v curl >/dev/null 2>&1; then
        apt-get update -y || true
        apt-get install -y --no-install-recommends curl || true
    fi
    ( cd /tmp \
        && curl -fLO https://github.com/knautilus/Utils/releases/download/v1.0/switch-libfribidi-1.0.12-1-any.pkg.tar.xz \
        && dkp-pacman -U --noconfirm switch-libfribidi-1.0.12-1-any.pkg.tar.xz ) \
        || echo "[provision] WARN: switch-libfribidi install failed"
fi

# Switch CPython 3.13 (built by the PyNX sibling repo) into portlibs — the Ren'Py ELF
# links libpython3.13.a and includes its headers.
NXPY="${NXPY:-$SRC/renpy_switch/PyNX_python3.13.0_horizonOS_switch/python_build/nxpy3.13.14}"
if [ -f "$NXPY/lib/libpython3.13.a" ]; then
    echo "[provision] installing PyNX libpython3.13 into portlibs"
    mkdir -p "$DEVKITPRO/portlibs/switch/include/python3.13"
    cp "$NXPY/lib/libpython3.13.a" "$DEVKITPRO/portlibs/switch/lib/"
    cp -r "$NXPY/include/nxpy/." "$DEVKITPRO/portlibs/switch/include/python3.13/"
else
    echo "[provision] WARN: PyNX libpython not found at $NXPY"
    echo "            Build PyNX first (in WSL) or the Ren'Py link will fail."
fi

# Host tools for the builds: scons (Godot), cmake/make/git (Ren'Py relink + git checkout).
echo "[provision] installing host build tools"
apt-get update -y || true
apt-get install -y --no-install-recommends scons cmake make git ca-certificates p7zip-full pkg-config || true
command -v scons >/dev/null 2>&1 || python3 -m pip install --break-system-packages scons || true

touch "$MARKER"
echo "[provision] done."
