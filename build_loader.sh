#!/usr/bin/env bash
set -euo pipefail

if [[ -z "${DEVKITPRO:-}" ]]; then
  echo "DEVKITPRO is not set. Install devkitPro and export DEVKITPRO." >&2
  echo "  https://devkitpro.org/wiki/Getting_Started" >&2
  exit 1
fi

cd "$(dirname "$0")"
[[ -f splash.png ]] && mkdir -p romfs/Contents && cp -f splash.png romfs/Contents/
make -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

echo
echo "Built: $(pwd)/game_picker.nro"
echo "Copy to sdmc:/switch/game_picker.nro"
echo "Also copy renpy_loader.nro, godot3_loader.nro and godot4_loader.nro to sdmc:/switch/"
echo "Place romfs assets in romfs/Contents/ (DejaVuSans.ttf, splash.png)"
