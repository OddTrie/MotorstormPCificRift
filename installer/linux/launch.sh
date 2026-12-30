#!/usr/bin/env bash
# Starts MotorStorm PCific Rift under Proton (preferred: vkd3d-proton runs its D3D12) or Wine.
# Sets what tools/play60.ps1 sets on Windows (the Windows launcher needs PowerShell, so it is not
# used here).
#   launch.sh [--rebuild] [--wine] [--launcher]
#   --launcher opens MotorStormLauncher.exe (mods, cheats, settings, Build game, Play) instead of the game.
#   PROTON=<path to a Proton folder> picks the Proton build; WINEPREFIX picks the Wine prefix.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
USE_WINE=0 LAUNCHER=0
for a in "$@"; do
    case "$a" in
        --rebuild) exec bash "$ROOT/installer/linux/build_game.sh" ;;
        --wine) USE_WINE=1 ;;
        --launcher) LAUNCHER=1 ;;
    esac
done
# With a compatibility tool set on the Steam shortcut (Proton-GE, say), Steam starts this script
# inside its runtime container. Proton started from in there runs, but Wine's TLS fails
# (schannel: SEC_E_INTERNAL_ERROR), so the online login never reaches Epic. Step out to the host
# through Steam's launcher service and run there; Steam still waits for the game to exit.
if [ "${container:-}" = pressure-vessel ] && [ -z "${MSPR_ON_HOST:-}" ] && [ -n "${SRT_LAUNCHER_SERVICE_ALONGSIDE_STEAM:-}" ] \
   && command -v steam-runtime-launch-client >/dev/null 2>&1; then
    # DISPLAY: in Game Mode Steam gives the game gamescope's game X display (:1); the host default (:0)
    # is Steam's own UI.
    PASS=(MSPR_ON_HOST=1)
    for v in SteamAppId SteamGameId SteamOverlayGameId DISPLAY SteamDeck SteamOS SteamClientLaunch SteamEnv LD_PRELOAD PROTON WINEDEBUG \
             $(compgen -e | grep -E '^(PS3_|MS_|PAD_|MOTORSTORM_)'); do
        [ -n "${!v+x}" ] && PASS+=("$v=${!v}")
    done
    exec steam-runtime-launch-client --bus-name="$SRT_LAUNCHER_SERVICE_ALONGSIDE_STEAM" --directory="$ROOT" -- \
        env "${PASS[@]}" bash "$ROOT/installer/linux/launch.sh" "$@"
fi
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
# Wine wants Windows paths; Z: maps the Linux root.
w() { echo "Z:${1//\//\\}"; }

# ---- The launcher (--launcher): MotorStormLauncher.exe under the same Proton/Wine and prefix as the
# game. Proton cannot start Linux programs for it, so this helper does: the launcher writes
# launcher_ipc/req-<id>.txt ("verb<TAB>arg"), the helper runs it with the output in out-<id>.txt and
# the exit code in done-<id>.txt. Only these verbs run; paths must be inside this folder
# (the disc picked with Game disc... aside).
launcher_do() {
    local verb="$1" arg="$2"
    case "$verb" in
        ping)  ;;   # the launcher checks at start that this helper is running
        play)  MS_UPDATE_CHECK=0 bash "$ROOT/installer/linux/launch.sh" ;;   # the launcher has looked already
        build) bash "$ROOT/installer/linux/build_game.sh" </dev/null ;;
        disc)  # the player's disc, picked in the launcher; builds the game too when this version is not built yet
               [ -f "$arg" ] || { echo "Not found: $arg"; return 2; }
               bash "$ROOT/installer/linux/build_game.sh" --if-needed --new-disc --disc "$arg" </dev/null ;;
        mod)   case "$(realpath -m "$arg")" in "$ROOT"/mods/*.py) ;; *) echo "Not a mod build script: $arg"; return 2 ;; esac
               ( cd "$ROOT" && PYTHONUTF8=1 python3 -u "$arg" ) ;;
        open)  case "$arg" in https://*) ;; *) case "$(realpath -m "$arg")" in "$ROOT"|"$ROOT"/*) ;; *) return 2 ;; esac ;; esac
               command -v xdg-open >/dev/null 2>&1 && xdg-open "$arg" >/dev/null 2>&1 & ;;
        *)     echo "Unknown request: $verb"; return 2 ;;
    esac
}
launcher_helper() {
    local ipc="$1" f id verb arg
    while :; do
        for f in "$ipc"/req-*.txt; do
            [ -e "$f" ] || continue
            id=${f##*/req-}; id=${id%.txt}
            verb="" arg=""; IFS=$'\t' read -r verb arg < "$f" || true; arg=${arg%$'\r'}
            mv -f "$f" "$ipc/run-$id.txt" 2>/dev/null || continue
            ( set +e; launcher_do "$verb" "$arg" >"$ipc/out-$id.txt" 2>&1; echo $? >"$ipc/done-$id.tmp"
              mv -f "$ipc/done-$id.tmp" "$ipc/done-$id.txt"; rm -f "$ipc/run-$id.txt" ) &
        done
        sleep 0.3
    done
}
# Game Mode (gamescope) shows a window only when it carries STEAM_GAME = the app id. Our Steam
# shortcut's game runs outside Steam's usual launch path and nothing sets it: the game ran, but
# Game Mode kept showing the launch spinner (or a blank screen). Tag the game's windows (class
# steam_app_<id>) while the game runs. Needs xwininfo and xprop (SteamOS has both); without, nothing.
tag_steam_windows() {
    local id="${SteamAppId:-}" me=$$ w tree main seen=" "
    [ -n "$id" ] && [ "$id" != 0 ] && [ -n "${GAMESCOPE_WAYLAND_DISPLAY:-}" ] || return 0
    command -v xwininfo >/dev/null 2>&1 && command -v xprop >/dev/null 2>&1 || return 0
    local n=0
    while kill -0 "$me" 2>/dev/null; do
        tree=$(xwininfo -root -tree 2>/dev/null | grep -F "\"steam_app_$id\"" || true)
        # The game's own window (title "MotorStormPR | ...") and the launcher's; Wine's helper windows stay untagged.
        for w in $(awk '/"(MotorStormPR \||PCific Rift Recomp)/ {print $1}' <<<"$tree"); do
            xprop -id "$w" STEAM_GAME 2>/dev/null | grep -q '= ' \
                || xprop -id "$w" -f STEAM_GAME 32c -set STEAM_GAME "$id" 2>/dev/null || true
        done
        # The launcher's settings windows, lists and message boxes are windows of their own: the ones
        # from the same program (same start of the window id), each tagged once.
        main=$(awk '/"PCific Rift Recomp/ {print $1; exit}' <<<"$tree")
        if [ -n "$main" ]; then
            for w in $(awk -v p="${main%?????}" 'index($1, p) == 1 && length($1) == length(p) + 5 && !/ 1x1\+/ {print $1}' <<<"$tree"); do
                case "$seen" in *" $w "*) continue ;; esac
                xprop -id "$w" -f STEAM_GAME 32c -set STEAM_GAME "$id" 2>/dev/null || true
                seen="$seen$w "
            done
        fi
        n=$((n + 1)); if [ $n -lt 300 ] || [ -n "$main" ]; then sleep 0.2; else sleep 2; fi
    done
}

if [ "$LAUNCHER" = 1 ]; then
    LEXE="$ROOT/MotorStormLauncher.exe"
    [ -f "$LEXE" ] || { echo "MotorStormLauncher.exe is missing from $ROOT." >&2; exit 1; }
    IPC="$ROOT/launcher_ipc"; rm -rf "$IPC"; mkdir -p "$IPC"
    launcher_helper "$IPC" & HELPER=$!
    tag_steam_windows & TAGGER=$!
    trap 'kill $HELPER $TAGGER 2>/dev/null; rm -rf "$IPC"' EXIT
    export WINEDEBUG="${WINEDEBUG:--all}"
    export MSPR_HOME="$(w "$HOME")"   # where the launcher's file picker opens
    cd "$ROOT"
    P=""; [ "$USE_WINE" = 0 ] && P=$(find_proton || true)
    if [ -n "$P" ]; then
        STEAM=$(cd "$P/../.." 2>/dev/null && pwd); [ -d "$STEAM/steamapps" ] || STEAM=$(cd "$P/../.." && cd .. && pwd)
        export STEAM_COMPAT_DATA_PATH="$ROOT/prefix" STEAM_COMPAT_CLIENT_INSTALL_PATH="${STEAM_COMPAT_CLIENT_INSTALL_PATH:-$STEAM}"
        mkdir -p "$STEAM_COMPAT_DATA_PATH"
        "$P/proton" run "$LEXE" || true
    else
        command -v wine >/dev/null || { echo "Neither Proton (install it from Steam) nor Wine was found." >&2; exit 1; }
        export WINEPREFIX="${WINEPREFIX:-$ROOT/prefix/wine}"; mkdir -p "$WINEPREFIX"
        wine "$LEXE" || true
    fi
    # Proton returns as soon as the launcher window closes; a game started from it keeps running
    # under the helper, so wait for that before tearing the helper down.
    while compgen -G "$IPC/run-*.txt" >/dev/null; do sleep 1; done
    exit 0
fi

EXE="$ROOT/build/MotorStormPR.exe"
[ -f "$EXE" ] || { echo "The game is not built yet: run $0 --rebuild" >&2; exit 1; }
[ -f "$ROOT/game/disc_tree.txt" ] || { echo "No disc set: run $0 --rebuild" >&2; exit 1; }
TREE="$(head -n1 "$ROOT/game/disc_tree.txt")"
# A disc folder is played from where it is: moved or deleted, say so (RecompLauncher shows exit 5's message).
[ -f "$TREE/PS3_GAME/USRDIR/EBOOT.BIN" ] || { echo "Your disc folder is no longer at $TREE: set the game up again with it." >&2; exit 5; }
# A dump made to a FAT32 drive splits each file over 4 GB (ms2.psarc) into name.66600, name.66601, ...
bash "$ROOT/installer/linux/join_split.sh" "$TREE/PS3_GAME" || { echo "Could not join the split files in $TREE (is the drive full?)." >&2; exit 1; }

# launcher.ini: fps, volume, res_scale, fxc_o3, recomp_logo, fullscreen, vsync, language (the Windows launcher's settings).
ini() { [ -f "$ROOT/launcher.ini" ] || return 0; sed -n "s/^$1=//p" "$ROOT/launcher.ini" 2>/dev/null | tail -n1 | tr -d '\r' || true; }
FPS=$(ini fps); VOL=$(ini volume); RES=$(ini res_scale); O3=$(ini fxc_o3); LOGO=$(ini recomp_logo); FS=$(ini fullscreen); VS=$(ini vsync)
LOGS="$ROOT/analysis/play60/$(date +%Y%m%d_%H%M%S)"; mkdir -p "$LOGS" "$ROOT/hdd0" "$ROOT/hdd1"

export PS3_VFS_ROOT="$(w "$TREE")" PS3_HDD0_ROOT="$(w "$ROOT/hdd0")" PS3_HDD1_ROOT="$(w "$ROOT/hdd1")"
export PS3_TITLE=MotorStormPR PS3_VOLUME="${VOL:-100}" PS3_VERBOSE=0 PS3_WINDOW_NOACTIVATE=0
export MOTORSTORM_FPS="${FPS:-30}" SPU_FLOAT_RZ=1 D3D12_VSYNC="${VS:-1}"
# Language (launcher.ini language, RecompLauncher's Language setting). Automatic is the
# system language, which in Steam's Game Mode reaches Proton as English.
LANGSEL=$(ini language); [ -n "$LANGSEL" ] && [ "$LANGSEL" != auto ] && export PS3_LANG="$LANGSEL"
# Lean SPU indirect-branch dispatch: Steam Deck driven races ~4% faster (HANDOFF 2026-12-03).
export SPU_IB_FAST="${SPU_IB_FAST:-1}"
export VTX_DECODE_SIMD=1 VTX_DECODE_WHOLE=1 VTX_PAGE_CACHE=1
export FIFOCALL=1 GCM_SEMA_ACQUIRE=1 GCM_SEMA_ACQUIRE_MS=2000
export RSX_VP_BULK=1 GCM_FAST_FLIP=1 GCM_TICK_LEGACY=0 GCM_IDLE_WAIT_MS=1
export VTX_STAGE=1 SRV_USED=0 VP_CB_USED=1 VTX_GPU_NORMAL=1
export RSX_RES_SCALE="${RES:-1}" FXC_O3="${O3:-1}"
export USLEEP_LOCKREADY=0 USLEEP_LOCKWAKE=1 MOTORSTORM_JOB_POLL_US=30
export MS_RECOMP_LOGO="${LOGO:-1}"
# Steering wheel (the launcher's Steering wheel window; on Windows the launcher sets these itself).
if [ "$(ini wheel)" = 1 ]; then
    export MS_WHEEL=1 MS_WHEEL_DEGREES="$(ini wheel_degrees)" MS_WHEEL_RANGE="$(ini wheel_range)" MS_WHEEL_DEADZONE="$(ini wheel_deadzone)"
    export MS_WHEEL_PEDAL_CURVE="$(ini wheel_pedal_curve)" MS_WHEEL_FF="$(ini wheel_ff)"
    : "${MS_WHEEL_DEGREES:=360}" "${MS_WHEEL_RANGE:=900}" "${MS_WHEEL_DEADZONE:=2}" "${MS_WHEEL_PEDAL_CURVE:=1.0}" "${MS_WHEEL_FF:=60}"
    [ "$(ini wheel_log)" != 0 ] && export MS_WHEEL_LOG="$(w "$ROOT/wheel_log.txt")"
    for k in axes buttons device steer_sign clutch padaxes; do
        v="$(ini wheel_$k)"; [ -n "$v" ] && export "MS_WHEEL_${k^^}=$v"
    done
fi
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

P=""; [ "$USE_WINE" = 0 ] && P=$(find_proton || true)
if [ -n "$P" ]; then
    STEAM=$(cd "$P/../.." 2>/dev/null && pwd); [ -d "$STEAM/steamapps" ] || STEAM=$(cd "$P/../.." && cd .. && pwd)
    export STEAM_COMPAT_DATA_PATH="$ROOT/prefix" STEAM_COMPAT_CLIENT_INSTALL_PATH="${STEAM_COMPAT_CLIENT_INSTALL_PATH:-$STEAM}"
    mkdir -p "$STEAM_COMPAT_DATA_PATH"
    echo "Proton: $P"
    tag_steam_windows &
    exec "$P/proton" run "$EXE" "$(w "$ROOT/game/EBOOT.elf")" >"$LOGS/stdout.txt" 2>&1
fi
command -v wine >/dev/null || { echo "Neither Proton (install it from Steam) nor Wine was found." >&2; exit 1; }
# Plain Wine needs vkd3d for D3D12 (Wine 9+ ships it) and d3dcompiler_47 (winetricks d3dcompiler_47).
export WINEPREFIX="${WINEPREFIX:-$ROOT/prefix/wine}"
mkdir -p "$WINEPREFIX"
tag_steam_windows &
exec wine "$EXE" "$(w "$ROOT/game/EBOOT.elf")" >"$LOGS/stdout.txt" 2>&1
