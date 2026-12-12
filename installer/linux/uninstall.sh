#!/usr/bin/env bash
# Removes MotorStorm PCific Rift. Asks before deleting saves (hdd0). Your disc is never touched.
set -euo pipefail
DEST="$(cd "$(dirname "$0")/../.." && pwd)"
[ -f "$DEST/version.txt" ] && [ -f "$DEST/installer/linux/launch.sh" ] || { echo "Not an install folder: $DEST"; exit 1; }
rm -f "$HOME/.local/bin/motorstorm-pr" "${XDG_DATA_HOME:-$HOME/.local/share}/applications/motorstorm-pr.desktop" \
      "${XDG_DATA_HOME:-$HOME/.local/share}/applications/motorstorm-pr-launcher.desktop"
KEEP=0
if [ -d "$DEST/hdd0" ]; then
    read -r -p "Delete your saves too ($DEST/hdd0)? [y/N] " r </dev/tty || r=""
    [[ "$r" =~ ^[Yy] ]] || KEEP=1
fi
if [ "$KEEP" = 1 ]; then
    find "$DEST" -mindepth 1 -maxdepth 1 ! -name hdd0 -exec rm -rf {} +
    echo "Removed. Saves kept in $DEST/hdd0"
else
    rm -rf "$DEST"; echo "Removed."
fi
