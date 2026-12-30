#!/usr/bin/env bash
# Installs MotorStorm PCific Rift for this user and builds it from the player's own disc.
# No root, no package manager: build tools are portable downloads; only python3 must already be there.
# The .run package unpacks here and runs:  bash installer/linux/install.sh
#   --dest <dir>        install folder (default ~/Games/MotorStorm-PR)
#   --disc <path>       disc folder, PS3_DISC.SFB or decrypted .iso
#   --eboot <file>      your own decrypted EBOOT.elf (skips the RPCS3 download)
#   --accept-xwin       accept Microsoft's license for the Windows SDK/CRT without asking
#   --no-build          install only; build later from the menu entry's "Rebuild game"
#   --background        build at low priority with half the jobs
#   --clean-tools | --keep-tools   delete / keep the downloaded build tools after the build
#   --steam | --no-steam           add / don't add to Steam (SteamOS) without asking
#   --cli               ask in the terminal even when a desktop is available
#   --machine           no questions; print STEP/PROGRESS/INFO/ERROR lines (used by setup.py)
# Front end, first that works: Tk window (setup.py) > zenity > kdialog > a terminal window > terminal.
# MSPR_FRONT=zenity|kdialog|cli forces one.
set -euo pipefail
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
HERE="$SRC/installer/linux"
DEST="$HOME/Games/MotorStorm-PR"
OLD="${XDG_DATA_HOME:-$HOME/.local/share}/motorstorm-pr"
[ -f "$OLD/version.txt" ] && DEST="$OLD"   # update an install made by 0.1.0 where it is
SELF="$0" ARGS=("$@")
DISC="" EBOOT="" XWIN_OK=0 BUILD=1 BGARG=() CLEAN="" STEAM="" FRONT="${MSPR_FRONT:-}"
while [ $# -gt 0 ]; do
    case "$1" in
        --dest) DEST="$2"; shift 2 ;;
        --disc) DISC="$2"; shift 2 ;;
        --eboot) EBOOT="$2"; shift 2 ;;
        --accept-xwin) XWIN_OK=1; shift ;;
        --no-build) BUILD=0; shift ;;
        --background) BGARG=(--background); shift ;;
        --clean-tools) CLEAN=1; shift ;;
        --keep-tools) CLEAN=0; shift ;;
        --steam) STEAM=1; shift ;;
        --no-steam) STEAM=0; shift ;;
        --cli) FRONT=cli; shift ;;
        --machine) FRONT=machine; shift ;;
        *) echo "Unknown option $1" >&2; exit 2 ;;
    esac
done
have() { command -v "$1" >/dev/null 2>&1; }
DESKTOP=0; { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; } && DESKTOP=1

# ---- Not as root: the menu entry, the motorstorm-pr command and Steam would be root's, and the game folder
# could not be written by the player, so nothing would start (#37). MSPR_UID: a test's own id.
if [ "${MSPR_UID:-$(id -u)}" = 0 ] && [ "${MSPR_ALLOW_ROOT:-0}" != 1 ]; then
    M="Setup was started as root (with sudo or su). Then the game does not show up in your menu or in Steam, and does not start.

Close this, open a new terminal without sudo, and run Setup again as your normal user. It never needs your password."
    if [ "$FRONT" = machine ]; then echo "ERROR ${M//$'\n'/\\n}"; exit 1; fi
    echo "$M" >&2
    if [ "$FRONT" != cli ] && [ "$DESKTOP" = 1 ]; then
        if have zenity; then zenity --error --width=480 --title="MotorStorm PCific Rift Setup" --text="$M" 2>/dev/null || true
        elif have kdialog; then kdialog --title "MotorStorm PCific Rift Setup" --error "$M" 2>/dev/null || true; fi
    fi
    exit 1
fi

# ---- Keep the PC awake (install + build can take an hour). Before the front end is picked, so the
# setup window, the dialogs, the terminal window and the build all run inside the inhibitor.
if [ -z "${RECOMP_AWAKE:-}" ]; then
    for t in systemd-inhibit elogind-inhibit; do
        if have "$t" && "$t" --what=sleep:idle --mode=block --who=X --why=check true >/dev/null 2>&1; then
            RECOMP_AWAKE=1 exec "$t" --what=sleep:idle --mode=block --who="MotorStorm PCific Rift Setup" \
                --why="Installing and building the game" bash "$SELF" "${ARGS[@]}"
        fi
    done
    if have gnome-session-inhibit && [ "$DESKTOP" = 1 ]; then
        RECOMP_AWAKE=1 exec gnome-session-inhibit --inhibit suspend:idle --reason "Building MotorStorm" bash "$SELF" "${ARGS[@]}"
    elif have kde-inhibit && [ "$DESKTOP" = 1 ]; then
        RECOMP_AWAKE=1 exec kde-inhibit --power bash "$SELF" "${ARGS[@]}"
    fi
    export RECOMP_AWAKE=0
fi
if [ "$RECOMP_AWAKE" = 1 ]; then
    AWAKE="The PC is kept from sleeping while Setup runs. The power button and closing the lid still put it to sleep (Steam Deck: plug it in and don't press power)."
else
    AWAKE="Setup could not stop the PC from sleeping. Turn off automatic sleep until it is done (Steam Deck: plug it in and don't press power)."
fi
export RECOMP_AWAKE

# ---- An install already in the folder: the button says Update, and no disc is needed.
installed() { [ -f "$1/build/MotorStormPR.exe" ] || [ -f "$1/installer/linux/install.sh" ]; }
have_disc() {  # the game data is still reachable from an earlier build
    [ -d "$1/game/disc/PS3_GAME/USRDIR" ] && return 0
    [ -f "$1/game/disc_tree.txt" ] && [ -d "$(head -n1 "$1/game/disc_tree.txt")/PS3_GAME/USRDIR" ]
}
have_eboot() { [ -f "$1/game/EBOOT.elf" ]; }

# ---- Install folder checks (RECOMP_INSTALLERS.md section 8). Fails with a plain reason.
check_dest() {
    local d="$1" p t fs need=12000000 free
    case "$d" in *:*|*$'\n'*) fail "The install folder cannot contain ':' or a line break: $d" ;; esac
    case "$d" in /*) ;; *) fail "Give the install folder as a full path: $d" ;; esac
    mkdir -p "$d" 2>/dev/null || fail "Cannot create $d. Is the drive mounted and writable?"
    t="$d/.mspr-check.$$"
    ( : > "$t" ) 2>/dev/null || fail "Cannot write to $d. Check the drive is mounted read-write and you own the folder. If Setup was run with sudo before, this gives the folder back to you:
  sudo chown -R $(id -un): \"$d\""
    printf '#!/bin/sh\nexit 0\n' > "$t"; chmod +x "$t" 2>/dev/null
    if ! "$t" 2>/dev/null; then rm -f "$t"
        fail "$d is on a drive mounted with 'noexec', so the game cannot run from it. Remount it without noexec, or pick another folder."; fi
    rm -f "$t"
    fs=$(stat -f -c %T "$d" 2>/dev/null || echo unknown)
    case "$fs" in ntfs|ntfs3|fuseblk|exfat|vfat|msdos|fat)
        fail "$d is on a $fs drive. Wine prefixes, symlinks and file permissions need a Linux filesystem (ext4, btrfs, xfs). Format the drive for Linux (Steam Deck: format the SD card in Game Mode), or pick another folder." ;; esac
    if ! ln -s . "$t" 2>/dev/null; then fail "$d does not support symlinks. Pick a folder on a Linux filesystem (ext4, btrfs, xfs)."; fi
    rm -f "$t"
    free=$(df -Pk "$d" 2>/dev/null | awk 'NR==2{print $4}')
    if [ -n "$free" ] && [ "$free" -lt "$need" ] && [ "$UPDATE" != 1 ]; then
        fail "Not enough space on the drive of $d: $((free / 1048576)) GB free, about 12 GB needed for the build."; fi
    case "$d" in /run/media/*|/media/*|/mnt/*)
        [ -d "$HOME/.var/app/com.valvesoftware.Steam" ] && info "Steam is the Flatpak version. If the game does not start from Steam, give it access to the drive:
  flatpak override --user --filesystem=\"$d\" com.valvesoftware.Steam" ;; esac
    return 0
}

# ---- Distro-aware hint for a missing package (read from /etc/os-release, never run)
pkg_hint() {  # pkg_hint <what>   what: python | tk
    local id="" like=""; [ -r /etc/os-release ] && { id=$(. /etc/os-release; echo "${ID:-}"); like=$(. /etc/os-release; echo "${ID_LIKE:-}"); }
    local fam=" $id $like "
    case "$1:$fam" in
        *" steamos "*|*" bazzite "*|*" silverblue "*|*" kinoite "*|*" bluefin "*|*" aurora "*)
            echo "Your system is read-only (immutable). Use the terminal installer instead: bash \"$SELF\" --cli" ;;
        python:*" debian "*|python:*" ubuntu "*) echo "sudo apt install python3" ;;
        tk:*" debian "*|tk:*" ubuntu "*) echo "sudo apt install python3-tk" ;;
        python:*" fedora "*|python:*" rhel "*) echo "sudo dnf install python3" ;;
        tk:*" fedora "*|tk:*" rhel "*) echo "sudo dnf install python3-tkinter" ;;
        python:*" arch "*) echo "sudo pacman -S python" ;;
        tk:*" arch "*) echo "sudo pacman -S tk" ;;
        python:*" suse "*|python:*" opensuse"*) echo "sudo zypper install python3" ;;
        tk:*" suse "*|tk:*" opensuse"*) echo "sudo zypper install python3-tk" ;;
        python:*" gentoo "*) echo "sudo emerge dev-lang/python" ;;
        tk:*" gentoo "*) echo "add USE=tk to dev-lang/python and re-emerge it" ;;
        python:*" void "*) echo "sudo xbps-install python3" ;;
        tk:*" void "*) echo "sudo xbps-install python3-tkinter" ;;
        python:*" alpine "*) echo "sudo apk add python3" ;;
        tk:*" alpine "*) echo "sudo apk add python3-tkinter" ;;
        python:*" nixos "*) echo "nix-shell -p python3" ;;
        tk:*" nixos "*) echo "nix-shell -p python3Packages.tkinter" ;;
        python:*) echo "install Python 3 with your distribution's package manager" ;;
        tk:*) echo "install Tkinter for Python 3 (often python3-tk) with your package manager" ;;
    esac
}

# ---- Pick the front end
if [ -z "$FRONT" ]; then
    if [ "$DESKTOP" = 1 ] && have python3 && python3 -c 'import tkinter' >/dev/null 2>&1; then
        exec python3 "$HERE/setup.py" "$DEST"
    elif [ "$DESKTOP" = 1 ] && have zenity; then FRONT=zenity
    elif [ "$DESKTOP" = 1 ] && have kdialog; then FRONT=kdialog
    else FRONT=cli; fi
fi
if [ "$FRONT" = cli ] && [ ! -t 0 ] && [ -z "${MSPR_IN_TERM:-}" ] && [ "$DESKTOP" = 1 ]; then
    # Double-clicked with no dialog tool: reopen in whatever terminal window exists.
    inner=(bash -c 'bash "$0" --cli "${@:1}"; read -r -p "Press Enter to close"' "$SELF" "${ARGS[@]}")
    for t in "${TERMINAL:-}" konsole gnome-terminal ptyxis kgx xfce4-terminal mate-terminal lxterminal qterminal \
             tilix terminator kitty alacritty foot wezterm x-terminal-emulator xterm; do
        [ -n "$t" ] && have "$t" || continue
        case "$t" in
            gnome-terminal) pre=("$t" --wait --) ;;
            ptyxis|kgx|tilix) pre=("$t" --) ;;
            xfce4-terminal|mate-terminal|terminator) pre=("$t" -x) ;;
            kitty|foot) pre=("$t") ;;
            wezterm) pre=("$t" start --) ;;
            *) pre=("$t" -e) ;;
        esac
        MSPR_IN_TERM=1 exec "${pre[@]}" "${inner[@]}"
    done
fi

TITLE="MotorStorm PCific Rift Setup"
Z() { zenity --title="$TITLE" --width=480 "$@" 2>/dev/null; }
K() { kdialog --title "$TITLE" "$@" 2>/dev/null; }
esc() { local s="${1//$'\n'/\\n}"; echo "$s"; }
ask() { local r; read -r -p "$1 " r </dev/tty || true; echo "$r"; }
info() {
    case "$FRONT" in zenity) Z --info --text="$1" ;; kdialog) K --msgbox "$1" ;;
        machine) echo "INFO $(esc "$1")" ;; *) echo "$1" ;; esac
}
fail() {
    case "$FRONT" in zenity) Z --error --text="$1" ;; kdialog) K --error "$1" ;;
        machine) echo "ERROR $(esc "$1")" ;; *) echo "$1" >&2 ;; esac
    exit 1
}
# yesno "question" Y|N [yes-label no-label] -> 0 for yes. --machine never asks: the default wins.
yesno() {
    case "$FRONT" in
        zenity) Z --question --text="$1" --ok-label="${3:-Yes}" --cancel-label="${4:-No}"; return ;;
        kdialog) K --yes-label "${3:-Yes}" --no-label "${4:-No}" --yesno "$1"; return ;;
        machine) [ "$2" = Y ]; return ;;
    esac
    local r; r=$(ask "$1 [$([ "$2" = Y ] && echo Y/n || echo y/N)]")
    [ -z "$r" ] && { [ "$2" = Y ]; return; }; [[ "$r" =~ ^[Yy] ]]
}
pick() {  # pick "title" -> path ("" when cancelled)
    case "$FRONT" in
        zenity) Z --file-selection --title="$1" --file-filter="Disc or EBOOT | *.iso *.ISO PS3_DISC.SFB *.elf *.ELF" --file-filter="All files | *" || true ;;
        kdialog) K --getopenfilename "$HOME" "*.iso *.ISO PS3_DISC.SFB *.elf *.ELF|Disc or EBOOT" || true ;;
    esac
}
GUI=0; case "$FRONT" in zenity|kdialog) GUI=1 ;; esac

VER="$(cat "$SRC/version.txt" 2>/dev/null || true)"
UPDATE=0; GO="Install"
if installed "$DEST"; then
    UPDATE=1; GO="Update"; OLDVER="$(cat "$DEST/version.txt" 2>/dev/null || echo "an older version")"
    WELCOME="MotorStorm PCific Rift: update from $OLDVER to $VER

Found an install in $DEST. Saves, settings and mods are kept. The game is rebuilt from the disc used last time, so no disc is needed.

The rebuild takes about 20-60 minutes and needs the build tools (downloaded again if they were deleted)."
else
    WELCOME="MotorStorm PCific Rift $VER

This installs the port and builds the game from YOUR disc (BCES00129, Europe). No game files come with it.

The build takes about 20-60 minutes and downloads several GB of build tools. Keep them if you want quicker updates."
fi
WELCOME="$WELCOME

$AWAKE"
case "$FRONT" in
    zenity) Z --question --ok-label="$GO" --cancel-label="Cancel" --text="$WELCOME" || exit 0 ;;
    kdialog) K --yes-label "$GO" --no-label "Cancel" --yesno "$WELCOME" || exit 0 ;;
    cli) echo "== $WELCOME"; echo ;;
esac

# ---- The one thing that must already be installed (curl, xz, bsdtar and 7z are optional)
if [ "$BUILD" = 1 ] && ! have python3; then
    fail "Python 3 is missing. Install it, then run Setup again:
  $(pkg_hint python)"
fi
# The game's code needs AVX2: say so before the disc is asked for. (The Tk window has its own warning;
# build_game.sh stops by itself. MSPR_CPUINFO: a test's own file in place of /proc/cpuinfo.)
CPUINFO="${MSPR_CPUINFO:-/proc/cpuinfo}"
if [ "$BUILD" = 1 ] && [ "$FRONT" != machine ] && ! { grep -qw avx2 "$CPUINFO" && grep -qw fma "$CPUINFO"; }; then
    yesno "This PC's processor isn't supported, so the game can't be built here.

Your processor: $(sed -n 's/^model name[^:]*: *//p' "$CPUINFO" | head -n1)
The game needs a processor with AVX2.

Install the files anyway, without building the game?" N "Install anyway" "Cancel" || exit 0
    BUILD=0
fi
# Ubuntu puts versioned LLVM tools under /usr/lib/llvm-N/bin.
for d in $(ls -d /usr/lib/llvm-*/bin 2>/dev/null | sort -V -r); do PATH="$PATH:$d"; done; export PATH

# ---- Install folder (dialog front ends; the Tk window has its own field)
if [ "$GUI" = 1 ] && [ "$DEST" != "$OLD" ]; then
    case "$FRONT" in
        zenity) yesno "Install to $DEST?" Y "Install here" "Choose folder" || {
                d=$(Z --file-selection --directory --title="Install folder" --filename="$HOME/") || exit 0; DEST="$d/MotorStorm-PR"; } ;;
        kdialog) yesno "Install to $DEST?" Y "Install here" "Choose folder" || {
                d=$(K --getexistingdirectory "$HOME") || exit 0; DEST="$d/MotorStorm-PR"; } ;;
    esac
elif [ "$FRONT" = cli ]; then
    d=$(ask "Install folder [$DEST]:"); [ -z "$d" ] || DEST="${d/#\~/$HOME}"
fi

# ---- Check the folder (second drives: mounted, writable, scripts allowed, Linux filesystem, space)
check_dest "$DEST"
export TMPDIR="$DEST/installer/work/tmp"; mkdir -p "$TMPDIR"
installed "$DEST" && UPDATE=1
OLD_DISC=0
[ "$UPDATE" = 1 ] && { have_disc "$DEST" || [ -f "$DEST/disc.txt" ]; } && OLD_DISC=1

# ---- Disc / EBOOT (an update reuses the disc from last time)
if [ "$BUILD" = 1 ] && [ -z "$DISC" ] && [ "$OLD_DISC" = 0 ]; then
    [ "$FRONT" = machine ] && fail "No disc given."
    if [ "$GUI" = 1 ]; then
        info "Next, pick your MotorStorm disc: a decrypted .iso, or PS3_DISC.SFB inside a disc folder.

If you use a disc folder, keep it: the game plays from it. An .iso can be deleted afterwards."
        DISC=$(pick "Your MotorStorm disc (.iso or PS3_DISC.SFB)"); [ -n "$DISC" ] || exit 0
    else
        echo "The game needs your MotorStorm disc (BCES00129, Europe) as a folder or a decrypted .iso."
        echo "If you use a disc folder, keep it: the game plays from it. An .iso can be deleted afterwards."
        DISC=$(ask "Path to the disc folder, PS3_DISC.SFB or .iso:")
    fi
    [ -n "$DISC" ] || fail "No disc given."
    if [ -z "$EBOOT" ]; then
        if [ "$GUI" = 1 ]; then
            if ! yesno "The disc's EBOOT.BIN must be decrypted.

Setup can download the official RPCS3, use it to decrypt, then delete it. Or you can give your own decrypted EBOOT.elf." Y "Use RPCS3" "I have EBOOT.elf"; then
                EBOOT=$(pick "Your decrypted EBOOT.elf"); [ -n "$EBOOT" ] || exit 0
            fi
        else
            echo "The disc's EBOOT.BIN is decrypted with the official RPCS3 (downloaded, then deleted)."
            EBOOT=$(ask "Or give your own decrypted EBOOT.elf (Enter to use RPCS3):")
        fi
    fi
fi
DISC="${DISC/#\~/$HOME}"; EBOOT="${EBOOT/#\~/$HOME}"
[ -z "$DISC" ] || [ -e "$DISC" ] || fail "Not found: $DISC"
[ -z "$EBOOT" ] || [ -f "$EBOOT" ] || fail "Not found: $EBOOT"
[ -z "$DISC" ] || DISC="$(realpath "$DISC")"; [ -z "$EBOOT" ] || EBOOT="$(realpath "$EBOOT")"

# ---- Microsoft's license (xwin downloads the MSVC C runtime and Windows SDK headers/libs)
if [ "$BUILD" = 1 ] && [ "$XWIN_OK" = 0 ] && [ ! -d "$DEST/tools/xwin/sdk" ]; then
    yesno "Building the game needs Microsoft's C runtime and Windows SDK, downloaded from Microsoft by xwin. They are under Microsoft's license:
https://go.microsoft.com/fwlink/?LinkId=2086102

Accept Microsoft's license and download them?" N "Accept" "Decline" \
        || fail "Cannot build without them. Run Setup again to accept."
fi
if [ "$BUILD" = 1 ] && [ -z "$CLEAN" ]; then
    if yesno "Delete the downloaded build tools (LLVM, Windows SDK, CMake; several GB) after the build?

Every update and rebuild needs them. If you delete them, they are downloaded again (several GB) next time." Y "Delete" "Keep"; then CLEAN=1; else CLEAN=0; fi
fi
ADDSTEAM=0
if have steamos-add-to-steam; then
    case "$STEAM" in 1) ADDSTEAM=1 ;; 0) ;; *) yesno "Add MotorStorm PCific Rift to Steam, so it shows up in Game Mode?" Y && ADDSTEAM=1 ;; esac
fi

# ---- Copy
say() { case "$FRONT" in machine) echo "STEP $1" ;; *) echo "== $1" ;; esac; }
say "Installing to $DEST"
mkdir -p "$DEST" || fail "Cannot create $DEST"
# Keep the player's saves, settings and anything already built.
tar -C "$SRC" --exclude=./hdd0 --exclude=./launcher.ini --exclude=./mods/mods.toml -cf - . | tar -C "$DEST" -xf -
[ -f "$DEST/launcher.ini" ] || [ ! -f "$SRC/launcher.ini" ] || cp "$SRC/launcher.ini" "$DEST/"   # the .tar.xz has none
[ -f "$DEST/mods/mods.toml" ] || [ ! -f "$SRC/mods/mods.toml" ] || cp "$SRC/mods/mods.toml" "$DEST/mods/"
chmod +x "$DEST"/installer/linux/*.sh

# ---- Command and menu entry
BIN="$HOME/.local/bin"; mkdir -p "$BIN"
# A game on a second drive: say so when the drive is not mounted, instead of failing silently.
cat > "$BIN/motorstorm-pr" <<WRAP
#!/bin/sh
L="$DEST/installer/linux/launch.sh"
if [ ! -f "\$L" ]; then
    M="MotorStorm PCific Rift is not found in $DEST. If it is on another drive, mount that drive (Steam Deck: insert the SD card) and try again."
    command -v notify-send >/dev/null 2>&1 && notify-send "MotorStorm PCific Rift" "\$M"
    command -v zenity >/dev/null 2>&1 && zenity --error --text="\$M" 2>/dev/null
    echo "\$M" >&2; exit 1
fi
# Steam starts shortcuts in the target's folder; start in the game folder whatever Steam set.
cd "$DEST" || exit 1
exec bash "\$L" "\$@"
WRAP
chmod +x "$BIN/motorstorm-pr"
# Steam (Add a Non-Steam Game, steamos-add-to-steam) takes Exec as the target and the target's
# folder as Start In, and keeps quotes literally. So the target is the wrapper, unquoted, on a
# path with no spaces (RECOMP_INSTALLERS.md: Steam shortcuts).
EXEC="$BIN/motorstorm-pr"
case "$BIN" in *" "*) EXEC="\"$BIN/motorstorm-pr\""; info "Your home folder has a space in its path; Steam may not start the game. If it does not, set the Steam shortcut's Target to $BIN/motorstorm-pr in quotes." ;; esac
APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"; mkdir -p "$APPS"
ICON="$DEST/assets/game.png"; [ -f "$ICON" ] || ICON="$DEST/assets/game.ico"
cat > "$APPS/motorstorm-pr.desktop" <<DESK
[Desktop Entry]
Type=Application
Name=MotorStorm PCific Rift
Comment=MotorStorm (PS3) recompiled for PC
Exec=$EXEC
Path=$DEST
Icon=$ICON
Terminal=false
Categories=Game;
Actions=Launcher;Rebuild;
[Desktop Action Launcher]
Name=Launcher (mods, cheats, settings)
Exec=$EXEC --launcher
[Desktop Action Rebuild]
Name=Rebuild game
Exec=bash -c 'bash "$DEST/installer/linux/build_game.sh"; read -p "Done. Enter to close"'
Terminal=true
DESK
# The launcher (mods, cheats, settings, Build game, Play) as its own menu entry.
cat > "$APPS/motorstorm-pr-launcher.desktop" <<DESK
[Desktop Entry]
Type=Application
Name=MotorStorm PCific Rift Launcher
Comment=Mods, cheats and settings, then Play
Exec=$EXEC --launcher
Path=$DEST
Icon=$ICON
Terminal=false
Categories=Game;
DESK
have update-desktop-database && update-desktop-database "$APPS" >/dev/null 2>&1 || true

# ---- Build
LOG="$DEST/installer/work/setup.log"; mkdir -p "$(dirname "$LOG")"
build_failed() { fail "The build failed:

$(grep -m1 '^ERROR' "$LOG" | sed 's/^ERROR //' || true)
$(grep -q '^ERROR' "$LOG" || tail -n 5 "$LOG")

Full log: $LOG"; }
if [ "$BUILD" = 1 ]; then
    a=(); [ -n "$DISC" ] && a+=(--disc "$DISC"); [ -n "$EBOOT" ] && a+=(--eboot "$EBOOT"); [ "$CLEAN" = 1 ] && a+=(--clean-tools)
    B=(bash "$DEST/installer/linux/build_game.sh" "${a[@]}" "${BGARG[@]}")
    set +e
    case "$FRONT" in
        machine)
            # Pass STEP/PROGRESS through; ERROR lines are reported once, by build_failed.
            "${B[@]}" 2>&1 | tee "$LOG" | grep --line-buffered -E '^(STEP|PROGRESS) '
            rc=${PIPESTATUS[0]}; set -e; [ "$rc" = 0 ] || build_failed ;;
        zenity)
            # zenity --progress: "# text" sets the label, a number sets the bar.
            "${B[@]}" 2>&1 | tee "$LOG" | while IFS= read -r l; do
                case "$l" in STEP\ *) echo "# ${l#STEP } (20-60 minutes in all)" ;; PROGRESS\ *) echo "${l#PROGRESS }" ;; esac
            done | Z --progress --auto-close --text="Starting the build..." --percentage=0
            rc=("${PIPESTATUS[@]}"); set -e
            [ "${rc[3]}" = 0 ] || fail "Setup was cancelled. Run it again to finish the build."
            [ "${rc[0]}" = 0 ] || build_failed ;;
        kdialog)
            # kdialog --progressbar prints a D-Bus handle; qdbus moves the bar. Without qdbus, a plain note.
            QD=""; for q in qdbus6 qdbus-qt6 qdbus qdbus-qt5; do have "$q" && { QD=$q; break; }; done
            ref=""; [ -n "$QD" ] && ref=$(K --progressbar "Starting the build..." 100)
            [ -n "$ref" ] || K --passivepopup "Building MotorStorm PCific Rift (20-60 minutes). A message appears when it is done." 15 &
            "${B[@]}" > "$LOG" 2>&1 &
            bp=$!
            if [ -n "$ref" ]; then
                tail -n +1 -f --pid=$bp "$LOG" 2>/dev/null | while IFS= read -r l; do
                    case "$l" in
                        STEP\ *) $QD $ref setLabelText "${l#STEP } (20-60 minutes in all)" >/dev/null 2>&1 ;;
                        PROGRESS\ *) $QD $ref Set "" value "${l#PROGRESS }" >/dev/null 2>&1 \
                            || $QD $ref org.freedesktop.DBus.Properties.Set org.kde.kdialog.ProgressDialog value "${l#PROGRESS }" >/dev/null 2>&1 ;;
                    esac
                    [ "$($QD $ref wasCancelled 2>/dev/null)" = true ] && { kill -- -$bp $bp 2>/dev/null; break; }
                done
            fi
            wait $bp; rc=$?
            [ -n "$ref" ] && $QD $ref close >/dev/null 2>&1
            set -e; [ "$rc" = 0 ] || build_failed ;;
        *)
            say "Building (about 20-60 minutes)"
            "${B[@]}" 2>&1 | tee "$LOG" | while IFS= read -r l; do
                case "$l" in STEP\ *) echo "-- ${l#STEP }" ;; PROGRESS\ *) printf '\r   %s%%   ' "${l#PROGRESS }" ;; *) echo "$l" ;; esac
            done
            rc=${PIPESTATUS[0]}; set -e; echo; [ "$rc" = 0 ] || build_failed ;;
    esac
fi

# ---- Steam (Steam Deck: shows up in Game Mode)
# Already in Steam (an update, or a reinstall): adding again would make a second entry.
in_steam() { local f; for f in "$HOME"/.steam/steam/userdata/*/config/shortcuts.vdf "$HOME"/.local/share/Steam/userdata/*/config/shortcuts.vdf; do
    [ -f "$f" ] && grep -aqF -e "motorstorm-pr.desktop" -e "$BIN/motorstorm-pr" "$f" && return 0; done; return 1; }
if [ "$ADDSTEAM" = 1 ] && in_steam; then
    ADDSTEAM=0; [ "$FRONT" = cli ] && echo "== Already in Steam; not adding it again."
fi
if [ "$ADDSTEAM" = 1 ]; then
    steamos-add-to-steam "$APPS/motorstorm-pr.desktop" >/dev/null 2>&1 \
        || info "Could not add it to Steam. In Steam: Games > Add a Non-Steam Game, then pick MotorStorm PCific Rift."
fi

DONE="MotorStorm PCific Rift is installed in $DEST. Start it from your applications menu, or with: motorstorm-pr"
[ "$UPDATE" = 1 ] && DONE="MotorStorm PCific Rift is updated to $VER in $DEST."
[ "$BUILD" = 1 ] || DONE="Installed without building. Build the game later from the menu entry's \"Rebuild game\" action."
case "$DISC" in *.iso|*.ISO) DONE="$DONE

The game no longer needs $DISC. You can delete it to free the space." ;; esac
case "$FRONT" in
    cli) echo "== $DONE"; echo "   (uninstall: bash $DEST/installer/linux/uninstall.sh)" ;;
    *) info "$DONE" ;;
esac
