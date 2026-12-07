#!/usr/bin/env bash
# MotorStorm PCific Rift on Linux, at the top of the release's .tar.xz (RecompLauncher's program).
#   MotorStormPR.sh                 plays (installer/linux/launch.sh: Proton or Wine)
#   MotorStormPR.sh --prepare [--disc=<.iso, disc folder or PS3_DISC.SFB>] [--accept-xwin] [--background]
#                                   builds the game from the player's disc with no questions, printing
#                                   "progress" lines (installer/linux/build_game.sh); stops at once
#                                   when this release is already built
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
if [ "${1:-}" = --prepare ]; then
    shift
    exec bash "$ROOT/installer/linux/build_game.sh" --machine --if-needed "$@"
fi
exec bash "$ROOT/installer/linux/launch.sh" "$@"
