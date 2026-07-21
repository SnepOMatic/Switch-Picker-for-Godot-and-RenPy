#!/usr/bin/env bash
#
# build_engines.sh — build the engine loader NROs that the game picker chains to.
#
# For each engine in the ENGINES table below the script:
#   1. checks out the requested branch in that engine's repo,
#   2. runs that engine's build,
#   3. copies the resulting NRO into ./dist/engines/ under the name the picker
#      expects (see game_picker.h: renpy_loader.nro / godot3_loader.nro /
#      godot4_loader.nro), ready to drop into sdmc:/switch/engines/ on the SD card.
#
# Run it from inside your devkitPro build environment (WSL / the devkitA64
# container) where scons, make, python3.13 and /opt/devkitpro are available:
#
#   ./build_engines.sh                # build every engine in the table
#   ./build_engines.sh godot4         # build only the named engine(s)
#   ./build_engines.sh renpy godot3
#
# Environment overrides:
#   DEVKITPRO   devkitPro root                     (default /opt/devkitpro)
#   OUT_DIR     where to place the finished NROs    (default <script dir>/dist/engines)
#   FETCH=1     run `git fetch` in each repo before checking out its branch
#
# Note: we deliberately do NOT stash or restore branches — each repo is left on
# whatever branch it built last. A dirty working tree can therefore block the
# `git checkout`; commit/stash your own changes first if that happens.

set -uo pipefail

# On Cygwin/MSYS/git-bash, tolerate CRLF line endings if the file happens to have
# them (otherwise `do`/`done` become `do\r`/`done\r` and parsing breaks).
(set -o igncr) 2>/dev/null && set -o igncr || true

# --- locations -------------------------------------------------------------
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
OUT_DIR="${OUT_DIR:-$SCRIPT_DIR/dist/engines}"

# IMPORTANT: run this in a LINUX devkitPro environment (WSL, or the devkitA64 Docker
# container) — NOT MSYS/git-bash. Under MSYS the native-Windows toolchain fails
# ("Cannot create temporary file in C:\WINDOWS") because scons hands gcc a scrubbed
# environment, and the engines' CMake build dirs are pinned to Linux paths
# (/mnt/d/...). Here we just ensure a writable temp dir exists.
export TMPDIR="${TMPDIR:-/tmp}"

# --- engine table ----------------------------------------------------------
# Fields, '|' separated:
#   name | repo (relative to this script) | branch | build command | built artifact (relative to repo) | dest name
#
#  * Ren'Py RECOMPILES the C loader: it copies sources/{main,game_picker}.c into
#    source/, forces a fresh main.o (main.c #includes game_picker.c), relinks
#    build/renpy-switch.elf, then repackages raw/renpy_loader.nro. It reuses the
#    already-assembled romfs (lib.zip, renpy/, renpy.py) and the configured CMake
#    build/ dir, so run RenpySwitch/build.bash once first to produce those. (For a
#    Python/.pyx engine change use rebuild_engine.sh — this rebuilds only the C.)
#  * Godot 3.x builds with `target=release tools=no`; Godot 4.x with
#    `target=template_release disable_path_overrides=no` (the `tools` option was
#    removed in 4.x; disable_path_overrides=no is REQUIRED so the release-template
#    runtime accepts --main-pack, which it rejects by default). The switch
#    SCsub emits bin/switch_<target>.nro — adjust the artifact column if a branch
#    names it differently. Each Godot build runs `git clean -xfd` first: godot3 and
#    godot4 share one checkout, and stale generated files / scons cache from the
#    other version otherwise poison the build (a full rebuild each time is the price
#    of one working tree serving two incompatible engine versions).
# Parallel build jobs, capped at 8 (override with JOBS=<n>). We take the smaller of
# the machine's core count and this cap so a big box doesn't overload the toolchain.
JOBS_CAP=8
NPROC="$(nproc 2>/dev/null || echo 4)"
JOBS="${JOBS:-$(( NPROC < JOBS_CAP ? NPROC : JOBS_CAP ))}"
ENGINES=(
  "renpy|../renpy_switch/RenpySwitch|8.5.3|cp sources/main.c source/main.c && cp sources/game_picker.c source/game_picker.c && cp sources/game_picker.h source/game_picker.h && find build -name 'main.o' -delete 2>/dev/null; ( cd build && make -j${JOBS} ) && bash build_loader.sh|raw/renpy_loader.nro|renpy_loader.nro"
  "godot3|../godot|3.6.0|git clean -xfd && scons platform=switch target=release tools=no -j${JOBS}|bin/switch_release.nro|godot3_loader.nro"
  "godot4|../godot|4.7.0|git clean -xfd && scons platform=switch target=template_release disable_path_overrides=no -j${JOBS}|bin/switch_template_release.nro|godot4_loader.nro"
)

# --- helpers ---------------------------------------------------------------
c_red=$'\e[31m'; c_grn=$'\e[32m'; c_ylw=$'\e[33m'; c_rst=$'\e[0m'
info(){ printf '%s==>%s %s\n' "$c_grn" "$c_rst" "$*"; }
warn(){ printf '%s!!%s %s\n'  "$c_ylw" "$c_rst" "$*" >&2; }
err(){  printf '%sXX%s %s\n'  "$c_red" "$c_rst" "$*" >&2; }

build_one(){
  local name=$1 rel=$2 branch=$3 cmd=$4 artifact=$5 dest=$6
  local repo
  repo="$(cd "$SCRIPT_DIR/$rel" 2>/dev/null && pwd)" || { err "[$name] repo not found: $rel"; return 1; }

  info "[$name] repo=$repo"
  if [[ ! -d "$repo/.git" ]]; then err "[$name] not a git repository: $repo"; return 1; fi

  # NOTE: `set -e` is IGNORED inside a function invoked in a condition (we're called
  # as `if build_one ...`), so every step below is checked explicitly — otherwise a
  # failed build would fall through and copy a stale artifact from a previous run.
  (
    cd "$repo" || { err "[$name] cannot cd $repo"; exit 1; }
    if [[ "${FETCH:-0}" = 1 ]]; then
      git fetch --all --tags --prune || { err "[$name] git fetch failed"; exit 1; }
    fi
    info "[$name] checking out $branch"
    git checkout "$branch" || { err "[$name] git checkout $branch failed"; exit 1; }
    info "[$name] building: $cmd"
    eval "$cmd" || { err "[$name] build command failed (exit $?)"; exit 1; }
    if [[ ! -f "$artifact" ]]; then
      err "[$name] expected artifact not produced: $artifact"
      warn "[$name] contents of $(dirname "$artifact")/:"
      ls -t "$(dirname "$artifact")" 2>/dev/null | head -10 >&2 || true
      exit 1
    fi
    mkdir -p "$OUT_DIR" || { err "[$name] cannot create $OUT_DIR"; exit 1; }
    cp -f "$artifact" "$OUT_DIR/$dest" || { err "[$name] copy failed"; exit 1; }
    info "[$name] $artifact  ->  $OUT_DIR/$dest"
  )
}

# --- run -------------------------------------------------------------------
mkdir -p "$OUT_DIR"
want=("$@")
declare -a done_ok=() done_fail=()

for row in "${ENGINES[@]}"; do
  IFS='|' read -r name rel branch cmd artifact dest <<<"$row"

  # If engine names were passed on the command line, only build those.
  if (( ${#want[@]} )); then
    skip=1
    for w in "${want[@]}"; do [[ "$w" == "$name" ]] && skip=0; done
    (( skip )) && continue
  fi

  if build_one "$name" "$rel" "$branch" "$cmd" "$artifact" "$dest"; then
    done_ok+=("$name ($branch) -> $dest")
  else
    err "[$name] BUILD FAILED"
    done_fail+=("$name")
  fi
done

echo
info "Summary"
if (( ${#done_ok[@]} )); then
  for o in "${done_ok[@]}"; do printf '  [ ok ] %s\n' "$o"; done
fi
if (( ${#done_fail[@]} )); then
  for f in "${done_fail[@]}"; do printf '  [fail] %s\n' "$f"; done
fi

if (( ${#done_fail[@]} )); then
  err "${#done_fail[@]} engine(s) failed — see the log above."
  exit 1
fi

info "All engines built. Copy $OUT_DIR/*.nro to sdmc:/switch/engines/ on your SD card."
