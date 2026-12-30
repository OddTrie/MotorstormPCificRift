#!/usr/bin/env bash
# Builds MotorStorm PCific Rift on Linux from the player's own disc (install.sh runs it, and so
# does "launch.sh --rebuild"). Nothing from the game ships with the installer:
#   1. EBOOT.elf: the player's own (--eboot), or the disc's EBOOT.BIN decrypted with the official
#      RPCS3 AppImage (downloaded, run with --decrypt, then deleted). Checked against SHA-256.
#   2. The disc tree (the game's data) (PS3_GAME only) is copied from a .iso into game/disc, or used in place.
#   3. Lifts the SPU and PPU code (installer/common/regen_*.py).
#   4. Cross-builds the Windows .exe with clang-cl/lld-link against xwin's CRT and SDK.
# Prints "STEP text" and "PROGRESS n".
#
#   build_game.sh [--disc <folder|.iso|PS3_DISC.SFB>] [--eboot <EBOOT.elf>] [--background] [--clean-tools]
#
# RecompLauncher's setup step (MotorStormPR.sh --prepare) adds:
#   --machine      print "progress <0..1> <text>" lines, "wrong-input game <why>" for a bad disc, and
#                  the reason for a failure last
#   --if-needed    "progress 1 Already built" and stop when build/MotorStormPR.exe is this version's
#   --copy-disc    copy a disc folder's PS3_GAME into game/disc too, so the game plays without it
#   --accept-xwin  the player accepted Microsoft's license for the Windows SDK and C runtime
#                  (with --machine, xwin is not downloaded without it)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
EBOOT_SHA=bbb7fe2545e54847483439f59cda54e907db23a111d7afe9a1b655624886b287
RPCS3_REPO=RPCS3/rpcs3-binaries-linux
XWIN_REPO=Jake-Shadle/xwin
DISC="" EBOOT="" BG=0; CLEAN_TOOLS=0 MACHINE=0 IF_NEEDED=0 COPY_DISC=0 XWIN_OK=0 NEW_DISC=0
while [ $# -gt 0 ]; do
    case "$1" in
        --disc) DISC="$2"; shift 2 ;;
        --disc=*) DISC="${1#--disc=}"; shift ;;
        --eboot) EBOOT="$2"; shift 2 ;;
        --eboot=*) EBOOT="${1#--eboot=}"; shift ;;
        --machine) MACHINE=1; shift ;;
        --if-needed) IF_NEEDED=1; shift ;;
        --copy-disc) COPY_DISC=1; shift ;;
        --new-disc) NEW_DISC=1; shift ;;
        --accept-xwin) XWIN_OK=1; shift ;;
        --background) BG=1; shift ;;
        --clean-tools) CLEAN_TOOLS=1; shift ;;
        *) echo "Unknown option $1" >&2; exit 2 ;;
    esac
done
STEP_TEXT=""
prog() { if [ "$MACHINE" = 1 ]; then printf 'progress %d.%02d %s\n' $(( $1 / 100 )) $(( $1 % 100 )) "$STEP_TEXT"; else echo "PROGRESS $1"; fi; }
step() { STEP_TEXT="$1"; [ "$MACHINE" = 1 ] || echo "STEP $1"; prog "$2"; }
# --machine: the reason goes last, on stdout (RecompLauncher shows a failed step's last lines).
die() { if [ "$MACHINE" = 1 ]; then echo "Building the game failed: $*"; else echo "ERROR: $*" >&2; fi; exit 1; }
# A disc the player picked that is wrong: RecompLauncher marks the pick and asks again.
bad_input() { [ "$MACHINE" = 1 ] && echo "wrong-input game $*"; die "$*"; }
# The game's code needs AVX2 (and FMA), so stop before anything is copied or downloaded.
# MSPR_CPUINFO: a test's own file in place of /proc/cpuinfo.
check_cpu() {
    local f="${MSPR_CPUINFO:-/proc/cpuinfo}"
    grep -qw avx2 "$f" && grep -qw fma "$f" && return 0
    die "This PC's processor ($(sed -n 's/^model name[^:]*: *//p' "$f" | head -n1)) isn't supported, so the game can't be built here. It needs a processor with AVX2."
}
[ "$IF_NEEDED" = 1 ] && [ -f "$ROOT/build/MotorStormPR.exe" ] || check_cpu
WORK="$ROOT/installer/work"; mkdir -p "$WORK" "$ROOT/game"
if [ "$BG" = 1 ]; then renice -n 10 $$ >/dev/null 2>&1 || true; fi

# ---- Tools from the distro (install.sh lists the packages)
need() { local c; for c in "$@"; do if command -v "$c" >/dev/null 2>&1; then command -v "$c"; return 0; fi; done; return 1; }
llvm() { need "$1" "$1-22" "$1-21" "$1-20" "$1-19" "$1-18" "$1-17" "$1-16" "$1-15" "$1-14"; }
PY=$(need python3) || die "python3 is missing"
# Downloads and unpacking: curl/wget/tar when present, else Python's standard library (pytools.py),
# so any distro works without installing packages.
PYT="$ROOT/installer/linux/pytools.py"
http() {
    if need curl >/dev/null; then curl -fsSL --retry 3 -H "User-Agent: recomp-installer" "$1"
    elif need wget >/dev/null; then wget -q --tries=3 --header="User-Agent: recomp-installer" -O - "$1"
    else "$PY" -I "$PYT" get "$1"; fi
}
fetch() { http "$1" > "$2"; }
# untar <archive> <dir>: drops the archive's top folder; Python handles .xz when tar can't.
untar() { tar -xf "$1" -C "$2" --strip-components=1 2>/dev/null || { rm -rf "${2:?}"/*; "$PY" -I "$PYT" untar "$1" "$2" 1; }; }
# latest_asset <owner/repo> <regex>: download URL of a release asset from GitHub's latest release.
latest_asset() {
    "$PY" -I "$PYT" assets "$1" | "$PY" -I -c "
import re, sys
for u in sys.stdin.read().split():
    if re.fullmatch(sys.argv[1], u.rsplit('/', 1)[-1]):
        print(u); break" "$2"
}
# ---- Disc
# refuse_tree <disc folder>: a still encrypted disc or another game's is refused here, before it is
# written to disc.txt (the next build would use it again) or replaces the disc from before.
refuse_tree() {
    local ids
    case "$(head -c 4 "$1/PS3_GAME/USRDIR/EBOOT.BIN" 2>/dev/null | od -An -tx1 | tr -d ' \n')" in
        53434500|7f454c46) ;;
        *) echo "The disc's EBOOT.BIN is not readable as a PS3 executable. Most often the disc image is still encrypted (Redump .iso dumps are): decrypt the .iso with its disc key (the .dkey from the same dump) and pick the decrypted .iso."; return 0 ;;
    esac
    ids=$(LC_ALL=C grep -aoE '[BN][CLP][A-Z]{2}[0-9]{5}' "$1/PS3_GAME/PARAM.SFO" 2>/dev/null | sort -u | tr '\n' ' ' || true)
    case " $ids" in " "|*" BCES00129 "*) ;; *) echo "This is another disc (${ids% }). The port needs the European MotorStorm Pacific Rift, BCES00129." ;; esac
}
if [ -n "$DISC" ]; then
    [ -e "$DISC" ] || bad_input "Not found: $DISC"
    DISC="$(realpath "$DISC")"
    # A file in the disc folder (PS3_DISC.SFB at its root) stands for the folder, and so does its PS3_GAME.
    if [ -f "$DISC" ] && [[ "${DISC,,}" != *.iso ]]; then DISC="$(dirname "$DISC")"; fi
    [ "$(basename "$DISC")" = PS3_GAME ] && DISC="$(dirname "$DISC")"
    if [ -d "$DISC" ] && [ ! -f "$DISC/PS3_GAME/USRDIR/EBOOT.BIN" ]; then
        bad_input "That folder holds no PS3_GAME/USRDIR/EBOOT.BIN. Pick the disc folder (the one with PS3_GAME in it) or a decrypted .iso."
    fi
    if [ -d "$DISC" ]; then WHY=$(refuse_tree "$DISC"); [ -z "$WHY" ] || bad_input "$WHY"; fi
    OLD_DISC=$(head -n1 "$ROOT/disc.txt" 2>/dev/null || true)
    echo "$DISC" > "$ROOT/disc.txt"
elif [ -f "$ROOT/disc.txt" ]; then DISC="$(head -n1 "$ROOT/disc.txt")"; fi
TREE="$DISC"
COPY="$ROOT/game/disc"
# A copy of a disc that was refused (still encrypted, say) must not stand in for the one picked now.
if [ -n "$DISC" ] && [ -e "$DISC" ] && [ -f "$COPY/PS3_GAME/USRDIR/EBOOT.BIN" ]; then
    case "$(head -c 4 "$COPY/PS3_GAME/USRDIR/EBOOT.BIN" | od -An -tx1 | tr -d ' \n')" in
        53434500|7f454c46) [ ! -f "$COPY/.refused" ] || rm -rf "$COPY" ;;
        *) rm -rf "$COPY" ;;
    esac
fi
# USE_COPY: play from the copy that is there. Not when the disc is a folder (played from where it is, as
# on Windows), and not when the player picked an .iso again in the launcher (the copy may be damaged).
USE_COPY=1
if [ -n "$DISC" ] && [ -e "$DISC" ]; then
    if [ "$NEW_DISC" = 1 ]; then USE_COPY=0
    elif [ "$COPY_DISC" = 0 ] && [ -f "$DISC/PS3_GAME/USRDIR/EBOOT.BIN" ]; then USE_COPY=0; fi
fi
if [ "$USE_COPY" = 1 ] && [ -d "$COPY/PS3_GAME/USRDIR" ]; then
    # Already copied out of an .iso earlier: the image is no longer needed (it may be deleted).
    TREE="$COPY"
elif [ -f "$DISC" ]; then
    # Only PS3_GAME (the game's data) is kept. PS3_UPDATE (Sony's console firmware) is skipped.
    step "Copying the game data out of the disc image" 1
    # A disc image has "CD001" at byte 32769. Anything else (a .7z/.zip/.rar renamed to .iso,
    # or a download that stopped early) fails later with a confusing extractor error.
    if [ "$(dd if="$DISC" bs=1 skip=32769 count=5 2>/dev/null)" != CD001 ]; then
        kind=""
        case "$(head -c 6 "$DISC" | od -An -tx1 | tr -d ' \n')" in
            377abcaf271c*) kind="a 7-Zip archive (.7z)";;
            fd377a585a00*) kind="an xz archive (.xz)";;
            504b0304*) kind="a zip archive";;
            52617221*) kind="a RAR archive";;
        esac
        if [ -n "$kind" ]; then
            bad_input "$(basename "$DISC") is $kind, not a disc image. Extract it first, then pick the .iso inside."
        fi
        bad_input "$(basename "$DISC") is not a disc image (.iso), or it is incomplete ($(stat -c %s "$DISC") bytes). Check the download or make the image again."
    fi
    # Read the ISO 9660 tree directly first. bsdtar guesses the format from the first bytes, and
    # a PS3 image whose region table starts 00 00 00 01/02/04 looks like an LZMA stream to it
    # ("Lzma library error: Corrupted input data"), so it is only a fallback.
    rm -rf "$COPY.tmp"; mkdir -p "$COPY.tmp"
    ok=0
    "$PY" -I "$PYT" iso "$DISC" "$COPY.tmp" PS3_GAME && ok=1
    if [ $ok = 0 ] && need bsdtar >/dev/null; then
        rm -rf "$COPY.tmp"; mkdir -p "$COPY.tmp"
        bsdtar -xf "$DISC" -C "$COPY.tmp" PS3_GAME && ok=1
    fi
    if [ $ok = 0 ] && need 7z >/dev/null; then
        rm -rf "$COPY.tmp"; mkdir -p "$COPY.tmp"
        7z x -y "-o$COPY.tmp" "$DISC" "PS3_GAME" -r >/dev/null || true
    fi
    [ -d "$COPY.tmp/PS3_GAME/USRDIR" ] || bad_input "The .iso holds no PS3_GAME folder. It must be a decrypted image."
    WHY=$(refuse_tree "$COPY.tmp")
    if [ -n "$WHY" ]; then
        rm -rf "$COPY.tmp"; if [ -n "${OLD_DISC:-}" ]; then echo "$OLD_DISC" > "$ROOT/disc.txt"; else rm -f "$ROOT/disc.txt"; fi
        bad_input "$WHY"
    fi
    rm -rf "$COPY"; mv "$COPY.tmp" "$COPY"
    echo "The game data is now in $COPY. You can delete $DISC to get the space back."
    TREE="$COPY"
elif [ "$COPY_DISC" = 1 ] && [ -d "$DISC/PS3_GAME/USRDIR" ]; then
    step "Copying the game data from your disc folder" 1
    rm -rf "$COPY.tmp"; mkdir -p "$COPY.tmp"
    cp -R "$DISC/PS3_GAME" "$COPY.tmp/" || die "Copying the game data failed. Is the drive full?"
    rm -rf "$COPY"; mv "$COPY.tmp" "$COPY"
    echo "The game data is now in $COPY. You can delete $DISC to get the space back."
    TREE="$COPY"
fi
[ -n "$TREE" ] || die "No game disc is set. Press Game disc... in the launcher and pick your decrypted .iso, or PS3_DISC.SFB in your disc folder (or give it here with --disc)."
[ "$(basename "$TREE")" = PS3_GAME ] && TREE="$(dirname "$TREE")"
[ -d "$TREE/PS3_GAME/USRDIR" ] || die "$TREE holds no PS3_GAME/USRDIR. Pick the disc folder or a decrypted .iso."
# A dump made to a FAT32 drive splits each file over 4 GB into name.66600, name.66601, ...
bash "$ROOT/installer/linux/join_split.sh" "$TREE/PS3_GAME" || die "Could not join the split files of the disc dump (is the drive full?)."
# launch.sh reads the disc tree from here.
echo "$TREE" > "$ROOT/game/disc_tree.txt"

# ---- Already built? RecompLauncher runs its setup step again after every release.
# build/build-version.txt is written only once a build has finished, and removed before one starts.
B="$ROOT/build"; STAMP="$B/build-version.txt"
VERSION=$(head -n1 "$ROOT/version.txt" 2>/dev/null | tr -d '\r' || true); VERSION=${VERSION:-dev}
if [ "$IF_NEEDED" = 1 ] && [ -f "$B/MotorStormPR.exe" ] && [ -f "$STAMP" ] && [ "$(head -n1 "$STAMP")" = "$VERSION" ]; then
    if [ "$MACHINE" = 1 ]; then echo "progress 1 Already built"; else step "Already built" 100; fi
    exit 0
fi
check_cpu

# ---- EBOOT.elf
ELF="$ROOT/game/EBOOT.elf"
ok_eboot() { [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$EBOOT_SHA" ]; }
# The wrong disc: if it was copied, the next pick is copied over it.
bad_disc() { [ "$TREE" != "$COPY" ] || : > "$COPY/.refused"; bad_input "$1"; }
MAGIC=""
if [ -f "$ELF" ] && ok_eboot "$ELF"; then
    step "Game executable already present" 3
elif [ -n "$EBOOT" ]; then
    step "Checking your EBOOT.elf" 3
    ok_eboot "$EBOOT" || die "That EBOOT.elf is not the BCES00129 (Europe) executable this port is built from."
    cp "$EBOOT" "$ELF"
else
    BIN="$TREE/PS3_GAME/USRDIR/EBOOT.BIN"
    [ -f "$BIN" ] || bad_input "$BIN not found. Pick the disc folder that holds PS3_GAME, or a decrypted .iso."
    DEC="$WORK/decrypt"; rm -rf "$DEC"; mkdir -p "$DEC/home"; cp "$BIN" "$DEC/EBOOT.BIN"
    MAGIC=$(head -c 4 "$DEC/EBOOT.BIN" | od -An -tx1 | tr -d ' \n')
fi
if [ -f "$ELF" ] && ok_eboot "$ELF"; then :
elif [ "$MAGIC" = 7f454c46 ]; then
    # Some dumps carry an EBOOT.BIN that is already decrypted (a plain ELF). RPCS3 skips those
    # without a word (no EBOOT.elf), so use it as it is.
    step "Your EBOOT.BIN is already decrypted" 3
    ok_eboot "$DEC/EBOOT.BIN" || bad_disc "This is not the European disc (BCES00129) this port is built from."
    cp "$DEC/EBOOT.BIN" "$ELF"; rm -rf "$DEC"
elif [ "$MAGIC" != 53434500 ]; then
    bad_disc "$BIN is not readable as a PS3 executable. Most often the disc image is still encrypted (Redump .iso dumps are): decrypt the .iso with its disc key (the .dkey from the same dump) and pick the decrypted .iso. Otherwise the dump is damaged or incomplete: dump the disc again."
else
    # The SELF's app info says what kind of executable it is: type 8 is a PSN (NPDRM) one, which
    # needs a license key RPCS3 asks for on a console nobody sees.
    be_hex() { dd if="$DEC/EBOOT.BIN" bs=1 skip="$1" count="$2" 2>/dev/null | od -An -tx1 | tr -d ' \n'; }
    AI=$((16#$(be_hex 40 8)))
    STYPE=0; [ "$AI" -gt 0 ] && [ "$AI" -lt 4096 ] && STYPE=$((16#$(be_hex $((AI + 12)) 4)))
    [ "$STYPE" != 8 ] || bad_disc "This EBOOT.BIN is from a PSN (download) copy. The port is built from the European disc, BCES00129."
    step "Downloading RPCS3 to decrypt EBOOT.BIN" 2
    URL=$(latest_asset "$RPCS3_REPO" '.*\.AppImage') || URL=""
    [ -n "$URL" ] || die "No RPCS3 Linux build found."
    fetch "$URL" "$DEC/rpcs3.AppImage"; chmod +x "$DEC/rpcs3.AppImage"
    # Unpacked rather than mounted: no FUSE needed (the Steam Deck and containers may lack it).
    (cd "$DEC" && ./rpcs3.AppImage --appimage-extract >/dev/null)
    step "Decrypting EBOOT.BIN" 3
    (cd "$DEC" && QT_QPA_PLATFORM=offscreen HOME="$DEC/home" XDG_CONFIG_HOME="$DEC/home/.config" \
        ./squashfs-root/AppRun --decrypt "$DEC/EBOOT.BIN" >"$WORK/decrypt.log" 2>&1) || true
    OUT=$(find "$DEC" -name EBOOT.elf -print -quit)
    [ -n "$OUT" ] || die "RPCS3 could not decrypt EBOOT.BIN (installer/work/decrypt.log). The disc dump may be damaged: dump the disc again, or decrypt EBOOT.BIN with RPCS3 yourself (Utilities > Decrypt PS3 Binaries) and put the EBOOT.elf at $ELF."
    ok_eboot "$OUT" || bad_disc "This is not the European disc (BCES00129) this port is built from."
    cp "$OUT" "$ELF"; rm -rf "$DEC"
fi

# ---- Build tools: only once the disc is known to be right (they take a few GB)
# cmake and ninja: the distro's, else the official builds in tools/ (Steam Deck has neither and a
# read-only system).
PATH="$ROOT/tools/cmake/bin:$ROOT/tools/ninja:$PATH"; export PATH
if ! need cmake >/dev/null; then
    step "Downloading CMake" 1
    URL=$(latest_asset Kitware/CMake 'cmake-[0-9.]+-linux-x86_64\.tar\.gz') && [ -n "$URL" ] || die "No CMake release found."
    rm -rf "$ROOT/tools/cmake.tmp"; mkdir -p "$ROOT/tools/cmake.tmp"
    fetch "$URL" "$WORK/cmake.tgz" && untar "$WORK/cmake.tgz" "$ROOT/tools/cmake.tmp" || die "Could not download CMake."
    rm -f "$WORK/cmake.tgz"
    rm -rf "$ROOT/tools/cmake"; mv "$ROOT/tools/cmake.tmp" "$ROOT/tools/cmake"
fi
if ! need ninja >/dev/null; then
    step "Downloading Ninja" 1
    URL=$(latest_asset ninja-build/ninja 'ninja-linux\.zip') && [ -n "$URL" ] || die "No Ninja release found."
    mkdir -p "$ROOT/tools/ninja"; fetch "$URL" "$WORK/ninja.zip"
    "$PY" -I -c "import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extract('ninja', sys.argv[2])" "$WORK/ninja.zip" "$ROOT/tools/ninja" \
        || die "Could not unpack Ninja."
    chmod +x "$ROOT/tools/ninja/ninja"; rm -f "$WORK/ninja.zip"
fi
CMAKE=$(need cmake) || die "cmake is missing"
# Microsoft's current C++ library needs Clang 19+. Older distros (Ubuntu 22.04: 15, 24.04: 18) get
# LLVM's own official Linux release in tools/llvm (downloaded once, about 1 GB unpacked).
cver() { "$1" --version 2>/dev/null | sed -n 's/.*version \([0-9]*\).*/\1/p' | head -n1; }
SYS_CLANG=$(llvm clang) || SYS_CLANG=""
if [ -x "$ROOT/tools/llvm/bin/clang" ] || [ -z "$SYS_CLANG" ] || [ "$(cver "$SYS_CLANG")" -lt 19 ]; then
    if [ ! -x "$ROOT/tools/llvm/bin/clang" ]; then
        step "Downloading LLVM (this distro's clang is older than 19)" 1
        URL=$(latest_asset llvm/llvm-project 'LLVM-[0-9.]+-Linux-X64\.tar\.xz') || URL=""
        [ -n "$URL" ] || die "No LLVM Linux release found."
        rm -rf "$WORK/llvm" "$ROOT/tools/llvm.tmp"; mkdir -p "$WORK/llvm" "$ROOT/tools/llvm.tmp"
        fetch "$URL" "$WORK/llvm/llvm.tar.xz"
        untar "$WORK/llvm/llvm.tar.xz" "$ROOT/tools/llvm.tmp" || die "Could not unpack LLVM."
        rm -rf "$WORK/llvm" "$ROOT/tools/llvm"; mv "$ROOT/tools/llvm.tmp" "$ROOT/tools/llvm"
    fi
    PATH="$ROOT/tools/llvm/bin:$PATH"; export PATH
fi
CLANG_CL=$(llvm clang-cl) || {
    # Some distros (Ubuntu 22.04) ship clang without the clang-cl name; the driver picks its mode from it.
    CLANG=$(llvm clang) || die "clang is missing"
    mkdir -p "$WORK/bin"; ln -sf "$(realpath "$CLANG")" "$WORK/bin/clang-cl"; CLANG_CL="$WORK/bin/clang-cl"; }
LLD_LINK=$(llvm lld-link) || die "lld-link is missing"
LLVM_RC=$(llvm llvm-rc) || die "llvm-rc is missing"
LLVM_LIB=$(llvm llvm-lib) || die "llvm-lib is missing"
LLVM_MT=$(llvm llvm-mt) || LLVM_MT=""
PROFDATA=$(llvm llvm-profdata) || PROFDATA=""
export CLANG_CL LLD_LINK LLVM_RC LLVM_LIB LLVM_MT

# ---- Lift
step "Writing the MP3 decoder stand-in" 4
mkdir -p "$ROOT/fw_hle/dev_flash/sys/external"
"$PY" -I "$ROOT/tools/make_flashmp3_stub.py" "$ROOT/fw_hle/dev_flash/sys/external/flashMP3.pic"
COMMON="$ROOT/installer/common"; SDK="$ROOT/ps3recomp-v0.18.0-win-x64/tools"
step "Lifting the SPU code" 5
"$PY" -I "$COMMON/regen_spu.py" "$ROOT" "$ELF" "$SDK"
prog 10
"$PY" -I "$COMMON/regen_ppu.py" "$ROOT" "$ELF" "$SDK" "$ROOT/ps3recomp/tools"
prog 25

# ---- Microsoft's CRT and Windows SDK (xwin; the player accepted Microsoft's license in install.sh)
export XWIN="$ROOT/tools/xwin"
if [ ! -d "$XWIN/sdk/include" ]; then
    if [ "$MACHINE" = 1 ] && [ "$XWIN_OK" != 1 ]; then
        die "Building needs Microsoft's Windows SDK and C runtime: accept Microsoft's license for them on the setup screen and set up again."
    fi
    step "Downloading the Windows SDK and C runtime (xwin)" 25
    URL=$(latest_asset "$XWIN_REPO" '.*x86_64-unknown-linux-musl\.tar\.gz') || URL=""
    [ -n "$URL" ] || die "No xwin build found."
    rm -rf "$WORK/xwin"; mkdir -p "$WORK/xwin"
    fetch "$URL" "$WORK/xwin/xwin.tgz"; tar -xzf "$WORK/xwin/xwin.tgz" -C "$WORK/xwin" 2>/dev/null \
        || "$PY" -I "$PYT" untar "$WORK/xwin/xwin.tgz" "$WORK/xwin"
    X=$(find "$WORK/xwin" -name xwin -type f -print -quit)
    "$X" --accept-license --cache-dir "$WORK/xwin/cache" splat --output "$XWIN" >"$WORK/xwin.log" 2>&1 \
        || die "xwin failed (installer/work/xwin.log)"
    rm -rf "$WORK/xwin"
fi

# ---- Configure
AVX=OFF
if grep -qw avx2 /proc/cpuinfo && grep -qw fma /proc/cpuinfo; then AVX=ON; fi
CORES=$(nproc); RAM=$(( $(awk '/MemTotal/{print $2}' /proc/meminfo) / 1048576 ))
# The lifted files are ~150k lines each; clang needs ~3 GB per job on them.
JOBS=$(( RAM / 3 )); [ "$JOBS" -gt "$CORES" ] && JOBS=$CORES; [ "$JOBS" -lt 1 ] && JOBS=1
if [ "$BG" = 1 ] && [ "$JOBS" -gt 1 ]; then JOBS=$(( JOBS / 2 )); fi
# The speed profile ships as text: an indexed .profdata from a newer LLVM cannot be read by an
# older one, so this LLVM writes its own. Without it the game still builds, only slower.
PGO=(-DPORT_PROFILE_MODE=OFF)
# It goes where 0.1.0 shipped its .profdata, the path older build folders were configured with.
if [ -n "$PROFDATA" ] && "$PROFDATA" merge "$COMMON/game.proftext" -o "$COMMON/game.profdata" >"$WORK/profdata.log" 2>&1; then
    PGO=(-DPORT_PROFILE_MODE=USE "-DPORT_PROFILE_DATA=$COMMON/game.profdata")
else
    echo "The speed profile could not be read (installer/work/profdata.log): building without it."
    rm -f "$COMMON/game.profdata"
fi
# Native float range in the SPURS jobs and SPU tasks (not bit-exact; the sound code stays exact).
# Linux builds are the Steam Deck's, where it is worth a few percent; it is what Deck tests measure.
FPN=(-DPORT_SPU_FP_NATIVE=ON -DPORT_SPU_FP_NATIVE_TASKS=ON -DPORT_SPU_FP_NATIVE_SOUND=OFF)
step "Configuring the build ($JOBS jobs, AVX2 $AVX)" 26
# An update builds on the old build folder with the release's own file dates, which can be older
# than the last build's objects: ninja then links a stale object (GitHub #14). When the last
# finished build was another version, date the shipped sources now (the lifted code is regenerated).
if [ -d "$B" ] && [ "$( [ -f "$STAMP" ] && head -n1 "$STAMP")" != "$VERSION" ]; then
    find "$ROOT/ps3recomp" "$ROOT/src" -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.cc' -o -name '*.h' \
        -o -name '*.hpp' -o -name '*.inc' -o -name '*.inl' -o -name '*.txt' -o -name '*.cmake' -o -name '*.rc' \
        -o -name '*.hlsl' \) -exec touch {} + 2>/dev/null || true
fi
rm -f "$STAMP"
# A build folder configured from another path (the same install built on Windows as W:\..., or the
# folder moved or reached through another mount) makes CMake refuse to configure: "CMakeCache.txt
# directory ... is different" (GitHub #23). Drop that configuration; the build starts over cleanly.
if [ -f "$B/CMakeCache.txt" ]; then
    WAS=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$B/CMakeCache.txt" | tr -d '\r')
    if [ "$WAS" != "$ROOT" ]; then
        echo "The build folder was set up from ${WAS:-another folder}: setting it up again here."
        rm -rf "$B/CMakeCache.txt" "$B/CMakeFiles" "$B/build.ninja" "$B/.ninja_deps" "$B/.ninja_log" "$B/cmake_install.cmake"
    fi
fi
CFG=(-S "$ROOT" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Port
    "-DCMAKE_TOOLCHAIN_FILE=$ROOT/installer/linux/xwin-toolchain.cmake" "-DPython3_EXECUTABLE=$PY"
    -DPORT_ENABLE_SPU=ON -DPORT_ENABLE_EOS=ON -DPORT_PPU_FASTMEM=ON -DPORT_SPU_AVX2=$AVX -DPORT_PPU_FMA=$AVX -DPORT_PPU_VMX_FMA4=$AVX -DPORT_THINLTO_SPU=ON
    -DPORT_SPU_NATIVE_RZ=$AVX -DPORT_SPU_ASSUME_RZ=$AVX -DPORT_SPU_HASWELL_TUNE=$AVX "-DRECOMP_DIR=$ROOT/recompiled_native" "-DSPU_DIR=$ROOT/spu_native" "${PGO[@]}" "${FPN[@]}")
# PORT_APP_RC=ON every time: a folder an earlier fallback (below) left without the icon gets it back.
"$CMAKE" "${CFG[@]}" -DPORT_APP_RC=ON \
    >"$WORK/configure.log" 2>&1 || { tail -n 30 "$WORK/configure.log"; die "Configuring the build failed (installer/work/configure.log)"; }

# ---- Build: ninja's [n/total] becomes PROGRESS 27..99
step "Compiling (this is the long part)" 27
: > "$WORK/build.log"
# Lines worth echoing: real errors only, not warnings that mention the FAILED() macro, and
# not source lines a compiler quotes under a warning (" 1527 |   ..."): one holding
# "ERROR: could not load" was reported as the build error in GitHub #14.
ERR_RE='(^|[[:space:]:])(fatal )?error( [A-Z]+[0-9]+)? ?:|^FAILED:|LLVM ERROR'
SRC_RE='^[[:space:]]*[0-9]*[[:space:]]*[|]'
game_build() {
    "$CMAKE" --build "$B" -j "$JOBS" --target MotorStormPR 2>&1 | {
        LAST=-1
        while IFS= read -r l; do
            echo "$l" >> "$WORK/build.log"
            if [[ "$l" =~ ^\[([0-9]+)/([0-9]+)\] ]]; then
                P=$(( 27 + 72 * BASH_REMATCH[1] / BASH_REMATCH[2] ))
                if [ "$P" != "$LAST" ]; then prog "$P"; LAST=$P; fi
            elif [[ "$l" =~ $ERR_RE && ! "$l" =~ $SRC_RE ]]; then echo "$l"; fi
        done
    }
    RC=${PIPESTATUS[0]}
}
set +e
game_build
# The icon and version info (app.rc) are the only step the game can do without. If the resource
# compiler is all that failed (GitHub #14), build again without them: a generic icon, same game.
# Its error stays in installer/work/build.noicon.log.
if [ "$RC" != 0 ] && grep -q '^FAILED:' "$WORK/build.log" && ! grep '^FAILED:' "$WORK/build.log" | grep -qv 'app\.rc\.res'; then
    echo "Compiling the game's icon (app.rc) failed: building without it. The game plays the same."
    mv -f "$WORK/build.log" "$WORK/build.noicon.log"; : > "$WORK/build.log"
    "$CMAKE" "${CFG[@]}" -DPORT_APP_RC=OFF >>"$WORK/configure.log" 2>&1 \
        || { tail -n 30 "$WORK/configure.log"; die "Configuring the build failed (installer/work/configure.log)"; }
    game_build
fi
set -e
if [ "$RC" != 0 ] || [ ! -f "$B/MotorStormPR.exe" ]; then
    # Repeat the first real errors at the end, where a player copies from. ninja follows each
    # FAILED: line with the command and then the tool's own output, which holds the reason:
    # show that (the command shortened). WHY: the first error line of the first failed step.
    ERRS=$(awk -v ere="$ERR_RE|out of memory|bad_alloc|Killed signal" -v sre="$SRC_RE" '
        /^FAILED:/ { if (++nf > 3) { blk = 0; next } print; blk = 1; n = 0; next }
        blk && (/^\[[0-9]+\/[0-9]+\]/ || /^ninja: /) { blk = 0 }
        blk && /^[[:space:]]*$/ { next }
        blk { if (++n > 30) { blk = 0; next }
              if (n == 1 && length($0) > 160) $0 = substr($0, 1, 157) "..."
              print "    " $0; next }
        $0 ~ ere && $0 !~ sre && ++ne <= 12 { print }' "$WORK/build.log" | head -n 40 || true)
    WHY=$(echo "$ERRS" | grep -v '^FAILED:' | sed 's/^    //' | grep -E "$ERR_RE|out of memory|bad_alloc|Killed signal" | grep -vE "$SRC_RE" | head -n1 || true)
    [ -n "$WHY" ] || WHY=$(echo "$ERRS" | awk '/^FAILED:/ { f = 1; c = 0; next } f && ++c == 2 && NF { sub(/^ +/, ""); print; exit }')
    [ -n "$WHY" ] || WHY=$(echo "$ERRS" | head -n1)
    if [ -n "$ERRS" ]; then echo "First errors in installer/work/build.log:"; echo "$ERRS" | sed 's/^/  /'; fi
    if echo "$ERRS" | grep -qE 'out of memory|bad_alloc|Killed signal'; then
        echo "The compiler ran out of memory. Close other programs and build again."
    fi
    die "The build failed (installer/work/build.log)${WHY:+: $WHY}"
fi
# Online: the EOS credentials go next to the exe (the SDK DLL is copied there by the build).
[ -f "$ROOT/eos.ini" ] && cp -f "$ROOT/eos.ini" "$B/"
echo "$VERSION" > "$STAMP"
if [ "$CLEAN_TOOLS" = 1 ]; then
    step "Removing the downloaded build tools" 99
    rm -rf "$ROOT/tools/llvm" "$ROOT/tools/xwin" "$ROOT/tools/cmake" "$ROOT/tools/ninja"
    echo "Build tools removed. A future update or rebuild downloads them again."
fi
step "Done" 100
