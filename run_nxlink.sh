#!/usr/bin/env bash
# Upload and run game_picker.nro on the Switch with nxlink stdio.
#
# Usage:
#   bash run_nxlink.sh 192.168.1.42
#   SWITCH_IP=192.168.1.42 bash run_nxlink.sh
#
# Requirements:
#   - Switch and PC on the same network
#   - nx-hbloader (or equivalent) running on the Switch, waiting for uploads
#   - devkitPro MSYS shell with DEVKITPRO set

set -euo pipefail

SWITCH_IP="${1:-${SWITCH_IP:-}}"
if [[ -z "$SWITCH_IP" ]]; then
  echo "Usage: $0 <switch-ip>" >&2
  echo "  or:  SWITCH_IP=<ip> $0" >&2
  echo >&2
  echo "Find the Switch IP in hbmenu: hold R on a title, or check your router." >&2
  exit 1
fi

if [[ -z "${DEVKITPRO:-}" ]]; then
  echo "DEVKITPRO is not set." >&2
  exit 1
fi

cd "$(dirname "$0")"
[[ -f splash.png ]] && mkdir -p romfs/Contents && cp -f splash.png romfs/Contents/

echo "Building debug binary..."
make DEBUG=1 -j"$(nproc 2>/dev/null || echo 4)"

echo
echo "Uploading game_picker.nro to $SWITCH_IP ..."
echo "After upload, printf output appears in this terminal (-s server on port 28280)."
echo "Press Ctrl+C to stop the nxlink server."
echo

exec nxlink -a "$SWITCH_IP" -s game_picker.nro
