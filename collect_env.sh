#!/usr/bin/env bash
# Run from MSYS2 devkitPro shell:  bash collect_env.sh
# Writes env.txt in the project root with build-environment diagnostics.

set -u
cd "$(dirname "$0")"
OUT="env.txt"

{
  echo "=== switch-picker build environment ==="
  echo "Collected: $(date -Iseconds 2>/dev/null || date)"
  echo "PWD: $(pwd)"
  echo

  echo "=== uname ==="
  uname -a 2>&1 || true
  echo

  echo "=== key env vars ==="
  for v in DEVKITPRO DEVKITARM DEVKITPPC MSYSTEM MSYSTEM_PREFIX PATH HOME USER SHELL; do
    printf '%s=%s\n' "$v" "${!v-}"
  done
  echo

  echo "=== tool paths ==="
  for cmd in make gcc g++ ld pkg-config aarch64-none-elf-gcc nxlink aarch64-none-elf-gdb; do
    printf '%-24s ' "$cmd:"
    if command -v "$cmd" >/dev/null 2>&1; then
      echo "$(command -v "$cmd")"
    else
      echo "(not found)"
    fi
  done
  echo

  echo "=== tool versions ==="
  for cmd in make gcc g++ ld pkg-config; do
    if command -v "$cmd" >/dev/null 2>&1; then
      echo "--- $cmd ---"
      "$cmd" --version 2>&1 | head -n 3
      echo
    fi
  done

  echo "=== devkitPro layout ==="
  DKP="${DEVKITPRO:-}"
  if [[ -n "$DKP" && -d "$DKP" ]]; then
    echo "DEVKITPRO exists: yes"
    for p in \
      "libnx/switch_rules" \
      "libnx/switch.specs" \
      "portlibs/switch/lib/libnx.a" \
      "portlibs/switch/lib/libSDL2.a" \
      "portlibs/switch/lib/libSDL2_image.a" \
      "portlibs/switch/lib/libSDL2_ttf.a" \
      "portlibs/switch/lib/libz.a" \
      "portlibs/switch/include/SDL2/SDL.h" \
      "portlibs/switch/include/switch.h" \
      "tools/bin/nacptool" \
      "tools/bin/elf2nro" \
      "tools/bin/nxlink" \
      "devkitA64/bin/aarch64-none-elf-gdb"; do
      if [[ -e "$DKP/$p" ]]; then
        echo "  OK  $p"
      else
        echo "  MISS $p"
      fi
    done
  else
    echo "DEVKITPRO missing or not a directory: ${DKP:-<unset>}"
  fi
  echo

  echo "=== pkg-config (switch) ==="
  if command -v pkg-config >/dev/null 2>&1; then
    export PKG_CONFIG_PATH="${DEVKITPRO:-}/portlibs/switch/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
    for pkg in libnx sdl2 SDL2_image SDL2_ttf zlib; do
      echo "--- $pkg ---"
      pkg-config --modversion "$pkg" 2>&1 || true
      pkg-config --cflags "$pkg" 2>&1 || true
      pkg-config --libs "$pkg" 2>&1 || true
      echo
    done
  else
    echo "pkg-config not available"
  fi
  echo

  echo "=== project files ==="
  ls -la
  echo
  if [[ -d romfs ]]; then
    echo "romfs/:"
    find romfs -type f 2>/dev/null | head -n 50
  else
    echo "romfs/: (missing)"
  fi
  echo

  echo "=== make dry-run / build attempt ==="
  if command -v make >/dev/null 2>&1; then
    echo "--- make -n ---"
    make -n 2>&1 || true
    echo
    echo "--- make clean ---"
    make clean 2>&1 || true
    echo
    echo "--- make -j$(nproc 2>/dev/null || echo 4) ---"
    make -j"$(nproc 2>/dev/null || echo 4)" 2>&1 || true
    echo "make exit: $?"
    echo
    if [[ -f game_picker.nro ]]; then
      echo "game_picker.nro: present ($(wc -c < game_picker.nro) bytes)"
    else
      echo "game_picker.nro: missing"
      ls -la *.nro 2>/dev/null || echo "(no .nro files)"
    fi
  else
    echo "make not available"
  fi
  echo

  echo "=== full PATH ==="
  echo "$PATH"
} > "$OUT" 2>&1

echo "Wrote $OUT ($(wc -l < "$OUT") lines)"
cat "$OUT"
