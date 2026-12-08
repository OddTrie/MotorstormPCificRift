#!/usr/bin/env bash
# Starts MotorStorm PCific Rift under Proton (preferred: vkd3d-proton runs its D3D12) or Wine.
# Sets what tools/play60.ps1 sets on Windows (the Windows launcher needs PowerShell, so it is not
# used here).
#   launch.sh [--rebuild] [--wine]
#   PROTON=<path to a Proton folder> picks the Proton build; WINEPREFIX picks the Wine prefix.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
USE_WINE=0
for a in "$@"; do
    case "$a" in
        --rebuild) exec bash "$ROOT/installer/linux/build_game.sh" ;;
        --wine) USE_WINE=1 ;;
    esac
done
# With a compatibility tool set on the Steam shortcut (Proton-GE, say), Steam starts this script
# inside its runtime container. Proton started from in there runs, but Wine's TLS fails
# (schannel: SEC_E_INTERNAL_ERROR), so the online login never reaches Epic. Step out to the host
# through Steam's launcher service and run there; Steam still waits for the game to exit.
if [ "${container:-}" = pressure-vessel ] && [ -z "${MSPR_ON_HOST:-}" ] && [ -n "${SRT_LAUNCHER_SERVICE_ALONGSIDE_STEAM:-}" ] \
   && command -v steam-runtime-launch-client >/dev/null 2>&1; then
    PASS=(MSPR_ON_HOST=1)
    for v in SteamAppId SteamGameId SteamOverlayGameId SteamDeck SteamOS SteamClientLaunch SteamEnv LD_PRELOAD PROTON WINEDEBUG \
             $(compgen -e | grep -E '^(PS3_|MS_|PAD_|MOTORSTORM_)'); do
        [ -n "${!v+x}" ] && PASS+=("$v=${!v}")
    done
    exec steam-runtime-launch-client --bus-name="$SRT_LAUNCHER_SERVICE_ALONGSIDE_STEAM" --directory="$ROOT" -- \
        env "${PASS[@]}" bash "$ROOT/installer/linux/launch.sh" "$@"
fi
EXE="$ROOT/build/MotorStormPR.exe"
[ -f "$EXE" ] || { echo "The game is not built yet: run $0 --rebuild" >&2; exit 1; }
[ -f "$ROOT/game/disc_tree.txt" ] || { echo "No disc set: run $0 --rebuild" >&2; exit 1; }
TREE="$(head -n1 "$ROOT/game/disc_tree.txt")"
# A disc folder is played from where it is: moved or deleted, say so (RecompLauncher shows exit 5's message).
[ -f "$TREE/PS3_GAME/USRDIR/EBOOT.BIN" ] || { echo "Your disc folder is no longer at $TREE: set the game up again with it." >&2; exit 5; }
# A dump made to a FAT32 drive splits each file over 4 GB (ms2.psarc) into name.66600, name.66601, ...
bash "$ROOT/installer/linux/join_split.sh" "$TREE/PS3_GAME" || { echo "Could not join the split files in $TREE (is the drive full?)." >&2; exit 1; }

# launcher.ini: fps, volume, res_scale, fxc_o3, recomp_logo, fullscreen, language (the Windows launcher's settings).
ini() { sed -n "s/^$1=//p" "$ROOT/launcher.ini" 2>/dev/null | tail -n1 | tr -d '\r'; }
FPS=$(ini fps); VOL=$(ini volume); RES=$(ini res_scale); O3=$(ini fxc_o3); LOGO=$(ini recomp_logo); FS=$(ini fullscreen)
LOGS="$ROOT/analysis/play60/$(date +%Y%m%d_%H%M%S)"; mkdir -p "$LOGS" "$ROOT/hdd0" "$ROOT/hdd1"

# Wine wants Windows paths; Z: maps the Linux root.
w() { echo "Z:${1//\//\\}"; }
export PS3_VFS_ROOT="$(w "$TREE")" PS3_HDD0_ROOT="$(w "$ROOT/hdd0")" PS3_HDD1_ROOT="$(w "$ROOT/hdd1")"
export PS3_TITLE=MotorStormPR PS3_VOLUME="${VOL:-100}" PS3_VERBOSE=0 PS3_WINDOW_NOACTIVATE=0
export MOTORSTORM_FPS="${FPS:-30}" SPU_FLOAT_RZ=1 D3D12_VSYNC=1
# Language (launcher.ini language, RecompLauncher's Language setting). Automatic is the
# system language, which in Steam's Game Mode reaches Proton as English.
LANGSEL=$(ini language); [ -n "$LANGSEL" ] && [ "$LANGSEL" != auto ] && export PS3_LANG="$LANGSEL"
# Lean SPU indirect-branch dispatch: Steam Deck driven races ~4% faster (HANDOFF 2026-12-03).
export SPU_IB_FAST="${SPU_IB_FAST:-1}"
export VTX_DECODE_SIMD=1 VTX_DECODE_WHOLE=1 VTX_PAGE_CACHE=1
export FIFOCALL=1 GCM_SEMA_ACQUIRE=1 GCM_SEMA_ACQUIRE_MS=2000
export RSX_VP_BULK=0 GCM_FAST_FLIP=1 GCM_TICK_LEGACY=0 GCM_IDLE_WAIT_MS=1
export VTX_STAGE=1 SRV_USED=0 VP_CB_USED=0 VTX_GPU_NORMAL=1
export RSX_RES_SCALE="${RES:-1}" FXC_O3="${O3:-1}"
export USLEEP_LOCKREADY=0 USLEEP_LOCKWAKE=1 MOTORSTORM_JOB_POLL_US=30
export MS_RECOMP_LOGO="${LOGO:-1}"
# RecompLauncher's Big Picture mode is played from the couch: full screen.
[ "${RECOMPLAUNCHER_MODE:-}" = bigpicture ] && FS=1
if [ "${FS:-0}" = 1 ]; then export PS3_FULLSCREEN=1; else unset PS3_FULLSCREEN; fi
# Sound effects (FMOD's DSP plugins) and music (the MP3 decoder stand-in).
export SPU_INTERP_UNLIFTED=1 MS_MP3_HLE=decode PS3_DEV_FLASH="$(w "$ROOT/fw_hle/dev_flash")"
export PS3_DEBUG="$(w "$LOGS/debug.txt")" RSX_CAP_DIR="$(w "$LOGS/rsxcap")"
# The game's own log: under Proton its stdout/stderr reach no file otherwise.
export PS3_LOG_FILE="$(w "$LOGS/game.log")"
# The last run's log at a fixed place: RecompLauncher sends the newest .log in analysis/play60 with a crash report.
ln -sfn "$LOGS/game.log" "$ROOT/analysis/play60/latest.log" 2>/dev/null || true
export WINEDEBUG="${WINEDEBUG:--all}"
# Under Proton the Deck controls (and any pad Steam Input wraps) only exist as Steam's virtual XInput pad.
export PAD_ALLOW_STEAM="${PAD_ALLOW_STEAM:-1}"
cd "$ROOT"

# Proton: $PROTON, else the newest one Steam has (official or GE in compatibilitytools.d).
find_proton() {
    [ -n "${PROTON:-}" ] && [ -x "$PROTON/proton" ] && { echo "$PROTON"; return; }
    local d
    for d in "$HOME/.steam/steam" "$HOME/.local/share/Steam" "$HOME/.var/app/com.valvesoftware.Steam/data/Steam"; do
        # A missing Steam folder makes ls fail; under pipefail that must not end the launcher.
        ls -d "$d"/compatibilitytools.d/*/ "$d"/steamapps/common/Proton*/ 2>/dev/null || true
    done | while read -r p; do [ -x "$p/proton" ] && echo "${p%/}"; done | sort -V | tail -n1
    return 0
}
P=""; [ "$USE_WINE" = 0 ] && P=$(find_proton || true)
if [ -n "$P" ]; then
    STEAM=$(cd "$P/../.." 2>/dev/null && pwd); [ -d "$STEAM/steamapps" ] || STEAM=$(cd "$P/../.." && cd .. && pwd)
    export STEAM_COMPAT_DATA_PATH="$ROOT/prefix" STEAM_COMPAT_CLIENT_INSTALL_PATH="${STEAM_COMPAT_CLIENT_INSTALL_PATH:-$STEAM}"
    mkdir -p "$STEAM_COMPAT_DATA_PATH"
    echo "Proton: $P"
    exec "$P/proton" run "$EXE" "$(w "$ROOT/game/EBOOT.elf")" >"$LOGS/stdout.txt" 2>&1
fi
command -v wine >/dev/null || { echo "Neither Proton (install it from Steam) nor Wine was found." >&2; exit 1; }
# Plain Wine needs vkd3d for D3D12 (Wine 9+ ships it) and d3dcompiler_47 (winetricks d3dcompiler_47).
export WINEPREFIX="${WINEPREFIX:-$ROOT/prefix/wine}"
mkdir -p "$WINEPREFIX"
exec wine "$EXE" "$(w "$ROOT/game/EBOOT.elf")" >"$LOGS/stdout.txt" 2>&1
