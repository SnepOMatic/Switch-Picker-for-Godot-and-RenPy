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
#   ./build_engines.sh baker          # the PC shader baker (prebuild_shaders.sh)
#
# Environment overrides:
#   DEVKITPRO   devkitPro root                     (default /opt/devkitpro)
#   OUT_DIR     where to place the finished NROs    (default <script dir>/dist/engines)
#   FETCH=1     run `git fetch` in each repo before checking out its branch
#   JOBS=<n>    parallel build jobs                 (default: every core)
#   MONO_NX_ROOT  mono-nx checkout for godot4mono    (default ../mono-nx)
#   FAST_UNSAFE=no  full SCons dependency scanning (default yes: cached includes,
#               much faster no-op/incremental builds on /mnt/d; turn off if a
#               header change ever fails to trigger a rebuild)
#   LTO=none    no link-time optimisation for the Godot builds (default full;
#               GODOT3_LTO / GODOT4_LTO set one engine and win over LTO)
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

# GCC's LTO backend (lto1) recurses deeply on big partitions and SEGFAULTs ("internal
# compiler error: Segmentation fault" in random files) when it runs out of the
# default 8 MB stack. Raise the stack limit for everything this script runs.
ulimit -s unlimited 2>/dev/null || ulimit -s "$(ulimit -H -s)" 2>/dev/null || true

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
#    names it differently. Godot 3 and Godot 4 now build from their own checkouts
#    (../godot3-switch, ../godot-switch) without `git clean`, so incremental builds
#    work. (The old shared ../godot checkout needed `git clean -xfd` between versions;
#    those rows are kept commented out below.)
# Parallel build jobs: every core by default (override with JOBS=<n>). scons needs an
# explicit number, so a bare -j isn't an option; nproc gives the full count.
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

# LTO for the Godot builds: LTO=<full|none> sets both, GODOT3_LTO / GODOT4_LTO set
# one (and win over LTO). Default full. no/off/0/false are accepted as "none".
lto_value() {
  case "${1,,}" in
    ""|full|yes|on|1|true) echo full ;;
    none|no|off|0|false) echo none ;;
    *) echo "$1" ;;
  esac
}
GODOT3_LTO="$(lto_value "${GODOT3_LTO:-${LTO:-full}}")"
GODOT4_LTO="$(lto_value "${GODOT4_LTO:-${LTO:-full}}")"

ENGINES=(
  # Ren'Py also repacks lib.zip (repack_lib.sh) when a .py under renpy-source is newer
  # than it, so Python-side engine edits reach the device too.
  "renpy|../renpy_switch/RenpySwitch|8.6.2|cp sources/main.c source/main.c && cp sources/game_picker.c source/game_picker.c && cp sources/game_picker.h source/game_picker.h && find build -name 'main.o' -delete 2>/dev/null; ( cd build && make -j${JOBS} ) && { if test ! -f raw/switch/romfs/Contents/lib.zip -o -n \"\$(find renpy-source/renpy renpy-source/renpy.py sources/switch_ssl.py repack_lib.sh \\( -name '*.py' -o -name repack_lib.sh \\) -newer raw/switch/romfs/Contents/lib.zip -print -quit 2>/dev/null)\"; then bash repack_lib.sh; fi; } && bash build_loader.sh|raw/renpy_loader.nro|renpy_loader.nro"
  # Godot 3 is built from the 3.6.3 + deko3d port checkout (../godot3-switch), like
  # Godot 4: working tree as-is (branch "-", no checkout, NO `git clean`). It has
  # its own Switch flags now: bundled thirdparty libs by default (platform/switch/
  # detect.py), deko3d=yes adds the deko3d rasterizer + on-device uam shader
  # compiler next to GL. uam's parser sources are generated first if missing
  # (needs bison, flex, python3-mako). lto=full: set GODOT3_LTO=none to skip.
  "godot3|../godot3-switch|-|if [ ! -f thirdparty/uam/generated/glsl/glsl_parser.cpp ]; then bash drivers/deko3d/uam_generate.sh; fi && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=switch target=release tools=no deko3d=yes module_mono_enabled=yes mono_nx_root=${MONO_NX_ROOT:-../mono-nx} lto=${GODOT3_LTO:-full} -j${JOBS}|bin/switch_release.mono.nro|godot3_loader.nro"
  # Previous GL-only Godot 3 build from the shared ../godot checkout:
  # "godot3|../godot|3.6.0|git clean -xfd && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=switch target=release tools=no -j${JOBS}|bin/switch_release.nro|godot3_loader.nro"
  # Godot 4 is built from the deko3d port checkout (../godot-switch) with the deko3d
  # RenderingDevice driver AND the GL backend, so the picker can boot either. Branch
  # "-" = build the working tree as-is: no checkout and NO `git clean` (that tree holds
  # uncommitted driver work, baked games, test projects...). disable_xr=no keeps the
  # XR classes that game scripts reference (see platform/switch/detect.py).
  # deko3d=yes also links glslang + SPIRV-Cross + uam so shader variants missing from
  # the baked .dksh compile on device (cached in user://shader_cache afterwards).
  # lto=full: link-time optimisation (slow, RAM-hungry link). Set GODOT4_LTO=none to skip.
  # One Godot 4 engine for GDScript AND C# games: module_mono_enabled=yes statically
  # links mono-nx's .NET 9 Mono runtime from ../mono-nx (its SDK release unpacked in
  # the repo root). .NET only starts for games exported with C#; the 768 MB managed
  # heap is reserved only when the picker passes --switch-dotnet (C# games), so
  # GDScript games keep the whole heap (godot-switch/platform/switch/switch_dotnet.cpp).
  # C# games also need the .NET 9 class library in sdmc:/switch/godot4/dotnet/. Objects get a .mono suffix.
  # (Was two builds, godot4 and godot4mono -> godot4_mono_loader.nro, until 2026-11.)
  # nvk_lib adds the Vulkan renderer (Mesa NVK): see godot4_vulkan below.
  # generate_glue.sh makes the GodotSharp.dll that ships inside the .nro. It builds the
  # Linux editor for that, so it takes a while, but only once per Godot version.
  "godot4|../godot-switch|-|if [ ! -f thirdparty/uam/generated/glsl/glsl_parser.cpp ]; then bash drivers/deko3d/uam_generate.sh; fi && if ! bash misc/switch/generate_glue.sh; then echo 'C# games will need GodotSharp.dll on the SD card'; fi && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=switch target=template_release deko3d=yes deko3d_debug=${DEKO3D_DEBUG:-no} disable_xr=no disable_path_overrides=no module_mono_enabled=yes mono_nx_root=${MONO_NX_ROOT:-../mono-nx} nvk_lib=\${NVK_LIB:-} voxel_gpu=no voxel_sqlite=no voxel_tests=no lto=${GODOT4_LTO:-full} -j${JOBS}|bin/switch_template_release.mono.nro|godot4_loader.nro"
  # The PC shader baker for Godot 4 games (prebuild_shaders.sh): a Linux x86_64
  # build of the same engine with deko3d_shader_baker=yes, which bakes a game's
  # shaders for the Switch with our uam fork linked in. template_debug: it only runs
  # games (no editor needed) and keeps error output; disable_path_overrides=no lets
  # it take --main-pack (templates refuse it by default).
  # Needs the usual Godot Linux build packages (see BUILD_SWITCH.md). Not part of
  # a plain ./build_engines.sh run: name it ("baker").
  "baker|../godot-switch|-|if [ ! -f thirdparty/uam/generated/glsl/glsl_parser.cpp ]; then bash drivers/deko3d/uam_generate.sh; fi && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=linuxbsd target=template_debug deko3d_shader_baker=yes disable_path_overrides=no -j${JOBS}|bin/godot.linuxbsd.template_debug.x86_64|godot4_shader_baker.x86_64"
  # Previous plain (no .NET) Godot 4 build:
  # "godot4|../godot-switch|-|if [ ! -f thirdparty/uam/generated/glsl/glsl_parser.cpp ]; then bash drivers/deko3d/uam_generate.sh; fi && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=switch target=template_release deko3d=yes deko3d_debug=${DEKO3D_DEBUG:-no} disable_xr=no disable_path_overrides=no lto=${GODOT4_LTO:-full} -j${JOBS}|bin/switch_template_release.nro|godot4_loader.nro"
  # Previous GL-only Godot 4 build from the shared ../godot checkout:
  # "godot4|../godot|4.7.0|git clean -xfd && scons fast_unsafe=${FAST_UNSAFE:-yes} platform=switch target=template_release disable_path_overrides=no -j${JOBS}|bin/switch_template_release.nro|godot4_loader.nro"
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
    if [[ "$branch" == "-" ]]; then
      info "[$name] building current working tree ($(git branch --show-current 2>/dev/null || echo detached))"
    else
      info "[$name] checking out $branch"
      git checkout "$branch" || { err "[$name] git checkout $branch failed"; exit 1; }
    fi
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

# Godot 4.8's build needs the zstandard module for Python. If it isn't installed, put a
# copy next to the build output, for the Python that runs scons.
godot4_python() {
  local py dir
  py="$(head -1 "$(command -v scons)" | sed -n 's/^#! *//p')"
  [ -n "$py" ] || py=python3
  $py -c 'import zstandard' 2>/dev/null && return 0
  dir="$SCRIPT_DIR/build_wsl/python"
  if ! PYTHONPATH="$dir" $py -c 'import zstandard' 2>/dev/null; then
    info "Installing Python's zstandard module in $dir"
    $py -m pip install --quiet --target "$dir" zstandard || python3 -m pip install --quiet --target "$dir" zstandard ||
      { err "Install it by hand: sudo apt install python3-zstandard"; return 1; }
  fi
  export PYTHONPATH="$dir${PYTHONPATH:+:$PYTHONPATH}"
}

# The Vulkan driver, if godot-switch's misc/switch/nvk/build.sh has made it.
godot4_vulkan() {
  local d
  [ -n "${NVK_LIB:-}" ] && return 0
  for d in "$SCRIPT_DIR/../godot-switch/bin/nvk" "$SCRIPT_DIR/dist/nvk"; do
    if [ -f "$d/libvulkan.a" ]; then export NVK_LIB="$d/libvulkan.a"; return 0; fi
  done
  warn "No Vulkan driver, so Godot 4 gets deko3d and OpenGL only. To make it (needs Docker):"
  warn "  bash ../godot-switch/misc/switch/nvk/build.sh"
}

# --- run -------------------------------------------------------------------
mkdir -p "$OUT_DIR"
want=("$@")
declare -a done_ok=() done_fail=()

for row in "${ENGINES[@]}"; do
  IFS='|' read -r name rel branch cmd artifact dest <<<"$row"

  # If engine names were passed on the command line, only build those. The PC
  # shader baker is only built when named.
  if (( ! ${#want[@]} )) && [[ "$name" == baker ]]; then
    continue
  fi
  if (( ${#want[@]} )); then
    skip=1
    for w in "${want[@]}"; do [[ "$w" == "$name" ]] && skip=0; done
    (( skip )) && continue
  fi

  [[ "$name" == godot4 || "$name" == baker ]] && { godot4_python || true; }

  [[ "$name" == godot4 ]] && godot4_vulkan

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
