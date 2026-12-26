#!/usr/bin/env bash
#
# prebuild_shaders.sh — compile a Godot 4 game's shaders for the Switch on this PC,
# and zip them up with the game, ready to unzip onto the SD card.
#
#   ./prebuild_shaders.sh [options] <game> [<game> ...]
#
# <game>: a .pck, an Android .apk, a .zip download (with a .pck, or an executable
# with the pack inside), or such an executable. Windows paths (E:\Games\x.zip)
# work too; prebuild_shaders.bat runs this from Windows (drag games onto it).
#
# Out comes <out>/<name>_switch.zip:
#   godot/<name>.pck              the game (unless --no-game)
#   godot/<name>.pck.dksh         its shaders, compiled for the Switch
#   switch/godot4/spec/*.dkspec   pipeline variants (--play only)
# Unzip it at the root of the SD card. The picker finds <name>.pck.dksh next to
# the game and passes it to the engine, so the game's first run on the Switch
# doesn't compile shaders. Anything the bake missed still compiles on the Switch
# the first time it's needed, as before.
#
# Options:
#   --play       Also run the game in a window here (1280x720) and play it for a
#                while: every shader and pipeline variant it draws is included.
#                Quit the game (close the window) to bake. Without --play the bake
#                loads every scene and material in the game, unattended.
#   --out DIR    Where to write (default: ./prebuilt_shaders).
#   --no-game    Leave the game out of the zip (shaders only; the game on the SD
#                card must then be the same file, named <name>.pck).
#   --keep       Keep the working files (converted .pck, .dksh, logs).
#   --icd lavapipe|dzn|system
#                Vulkan driver. lavapipe: Mesa's software Vulkan (the default for
#                the unattended bake, which draws nothing). dzn: Mesa's Vulkan on
#                Direct3D 12, i.e. this PC's own GPU under WSL (the default for
#                --play when installed; some games crash under lavapipe).
#                system: whatever the Vulkan loader picks.
#
# Needs (WSL/Ubuntu): python3, and for the unattended bake xvfb + lavapipe:
#   sudo apt install python3 xvfb mesa-vulkan-drivers libvulkan1
# For --play under WSL, the GPU Vulkan driver (dzn), which Ubuntu's own Mesa
# leaves out; the kisak-mesa PPA has it:
#   sudo add-apt-repository ppa:kisak/kisak-mesa && sudo apt upgrade
# and the baker, built once (and again after engine changes) with:
#   ./build_engines.sh baker
#
# Godot 3 games need no bake: the Godot 3 engine compiles their shaders on the
# Switch, and they are not baked here.

set -uo pipefail
(set -o igncr) 2>/dev/null && set -o igncr || true

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BAKER="${BAKER:-$SCRIPT_DIR/dist/engines/godot4_shader_baker.x86_64}"
ENGINE_NRO="$SCRIPT_DIR/dist/engines/godot4_loader.nro"

c_red=$'\e[31m'; c_grn=$'\e[32m'; c_ylw=$'\e[33m'; c_rst=$'\e[0m'
info(){ printf '%s==>%s %s\n' "$c_grn" "$c_rst" "$*"; }
warn(){ printf '%s!!%s %s\n' "$c_ylw" "$c_rst" "$*" >&2; }
err(){  printf '%sXX%s %s\n' "$c_red" "$c_rst" "$*" >&2; }

usage(){ sed -n '3,40p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-1}"; }

PLAY=0; OUT="$PWD/prebuilt_shaders"; WITH_GAME=1; KEEP=0; ICD=""
games=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --play) PLAY=1; shift ;;
    --out) OUT="$2"; shift 2 ;;
    --out=*) OUT="${1#--out=}"; shift ;;
    --no-game) WITH_GAME=0; shift ;;
    --keep) KEEP=1; shift ;;
    --icd) ICD="$2"; shift 2 ;;
    --icd=*) ICD="${1#--icd=}"; shift ;;
    -h|--help) usage 0 ;;
    -*) err "unknown option: $1"; usage ;;
    *) games+=("$1"); shift ;;
  esac
done
(( ${#games[@]} )) || usage

# Windows paths (from prebuild_shaders.bat or typed) -> WSL paths.
to_unix(){
  if [[ "$1" =~ ^[A-Za-z]:[\\/] ]] && command -v wslpath >/dev/null; then wslpath -u "$1"; else printf '%s' "$1"; fi
}
OUT="$(to_unix "$OUT")"

# --- checks ------------------------------------------------------------------
command -v python3 >/dev/null || { err "python3 is missing: sudo apt install python3"; exit 1; }
if [[ ! -x "$BAKER" ]]; then
  err "The shader baker isn't built yet: $BAKER"
  err "Build it once with:  ./build_engines.sh baker"
  exit 1
fi
if [[ -f "$ENGINE_NRO" && "$ENGINE_NRO" -nt "$BAKER" ]]; then
  warn "The Switch engine (dist/engines/godot4_loader.nro) is newer than the baker."
  warn "If shader code changed since, the Switch ignores this bake (or recompiles parts of it)."
  warn "Rebuild the baker to match:  ./build_engines.sh baker"
fi

icd_json(){ ls /usr/share/vulkan/icd.d/$1_icd*.json 2>/dev/null | head -1; }
if [[ -z "$ICD" ]]; then
  if (( PLAY )); then
    [[ -n "$(icd_json dzn)" ]] && ICD=dzn || ICD=system
  else
    ICD=lavapipe
  fi
fi
VK_ENV=()
case "$ICD" in
  lavapipe|dzn)
    j="$(icd_json "$([[ $ICD == lavapipe ]] && echo lvp || echo dzn)")"
    if [[ -z "$j" ]]; then
      err "The $ICD Vulkan driver isn't installed (/usr/share/vulkan/icd.d/): sudo apt install mesa-vulkan-drivers libvulkan1"
      err "(dzn, the GPU one, is in Mesa 23.1 and later; or pass --icd system)"
      exit 1
    fi
    VK_ENV=(VK_ICD_FILENAMES="$j" VK_DRIVER_FILES="$j")
    # dzn runs on WSL's Direct3D 12 (libd3d12.so in /usr/lib/wsl/lib).
    [[ "$ICD" == dzn && -d /usr/lib/wsl/lib ]] && VK_ENV+=(LD_LIBRARY_PATH="/usr/lib/wsl/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}") ;;
  system)
    (( PLAY )) && warn "No GPU Vulkan driver (dzn) found, so the game may run on software Vulkan (llvmpipe), which some games crash on. Under WSL: sudo add-apt-repository ppa:kisak/kisak-mesa && sudo apt upgrade" ;;
  *) err "--icd: lavapipe, dzn or system"; exit 1 ;;
esac

RUNNER=()
if (( ! PLAY )); then
  if command -v xvfb-run >/dev/null; then
    RUNNER=(xvfb-run -a -s "-screen 0 1280x720x24")
  elif [[ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]]; then
    err "No display for the bake: sudo apt install xvfb"
    exit 1
  fi
elif [[ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]]; then
  err "--play needs a desktop to open the game's window in (WSLg on Windows 11, or an X server)."
  exit 1
fi

mkdir -p "$OUT" || { err "cannot create $OUT"; exit 1; }
ok=(); failed=()

# --- one game ----------------------------------------------------------------
bake_one(){
  local src; src="$(to_unix "$1")"
  [[ -f "$src" ]] || { err "no such file: $1"; return 1; }
  local base name work pck dksh log ver
  base="$(basename "$src")"
  name="${base%.*}"
  work="$OUT/$name.work"
  mkdir -p "$work" || return 1
  pck="$work/$name.pck"
  dksh="$pck.dksh"
  log="$work/bake.log"
  rm -rf "$dksh" "$dksh.spec"

  info "[$name] reading $base"
  ver="$(python3 "$SCRIPT_DIR/game_to_pck.py" "$src" "$pck")" || { err "[$name] not a Godot game this can read"; return 1; }
  if [[ "$ver" == 1 ]]; then
    warn "[$name] is a Godot 3 game: nothing to bake (the Godot 3 engine compiles its shaders on the Switch)."
    return 0
  fi

  local mode_args=() extra=()
  if (( PLAY )); then
    info "[$name] starting the game: play it for a while, then close the window to bake."
    mode_args=(--deko3d-capture "$dksh")
    extra=(--resolution 1280x720)
  else
    info "[$name] baking (loads every scene and material; this can take a while)"
    mode_args=(--deko3d-bake "$dksh")
    extra=(--audio-driver Dummy)
  fi

  info "[$name] Vulkan driver: $ICD"
  local t0=$SECONDS
  env "${VK_ENV[@]}" "${RUNNER[@]}" "$BAKER" \
      --rendering-driver vulkan --rendering-method mobile \
      --main-pack "$pck" "${extra[@]}" "${mode_args[@]}" \
      --log-file "$log" >"$work/bake.out" 2>&1
  local rc=$?
  grep -m1 -E '^Vulkan .* Using Device' "$work/bake.out" | sed "s/^/   [$name] /"
  grep -E '^deko3d bake: (preloaded|wrote|[0-9]+ pipeline)' "$work/bake.out" | sed "s/^/   [$name] /"
  if [[ ! -s "$dksh" ]]; then
    err "[$name] the bake produced no shaders (exit $rc). Log: $work/bake.out"
    tail -15 "$work/bake.out" >&2
    return 1
  fi
  info "[$name] baked in $(( SECONDS - t0 )) s"

  # Zip: SD card layout.
  local zip="$OUT/${name}_switch.zip"
  python3 - "$zip" "$name" "$pck" "$dksh" "$dksh.spec" "$WITH_GAME" <<'PY' || { err "[$name] zipping failed"; return 1; }
import os, sys, zipfile
zip_path, name, pck, dksh, spec_dir, with_game = sys.argv[1:7]
tmp = zip_path + ".part"
n_spec = 0
with zipfile.ZipFile(tmp, "w", allowZip64=True) as z:
    if with_game == "1":
        # The pack is mostly compressed data already: store it.
        z.write(pck, f"godot/{name}.pck", compress_type=zipfile.ZIP_STORED)
    z.write(dksh, f"godot/{name}.pck.dksh", compress_type=zipfile.ZIP_DEFLATED)
    if os.path.isdir(spec_dir):
        for f in sorted(os.listdir(spec_dir)):
            if f.endswith(".dkspec"):
                z.write(os.path.join(spec_dir, f), f"switch/godot4/spec/{f}", compress_type=zipfile.ZIP_DEFLATED)
                n_spec += 1
os.replace(tmp, zip_path)
print(f"   [{name}] {zip_path}: {'game + ' if with_game == '1' else ''}shaders ({os.path.getsize(dksh) >> 10} KB)"
      + (f" + {n_spec} pipeline variant(s)" if n_spec else ""))
PY
  (( KEEP )) || rm -rf "$work"
  return 0
}

for g in "${games[@]}"; do
  if bake_one "$g"; then ok+=("$g"); else failed+=("$g"); fi
done

echo
(( ${#ok[@]} )) && info "Done: ${#ok[@]} game(s). Unzip each *_switch.zip at the root of the SD card."
if (( ${#failed[@]} )); then
  err "Failed: ${failed[*]}"
  exit 1
fi
