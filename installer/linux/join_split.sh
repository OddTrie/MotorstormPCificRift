#!/usr/bin/env bash
# A PS3 dump made to a FAT32 drive (multiMAN, webMAN) splits each file over 4 GB into name.66600,
# name.66601, ... The game opens the whole file (ms2.psarc), so this joins the parts back into it
# and then deletes them. Run by build_game.sh and launch.sh; does nothing when there are no parts.
#   join_split.sh <PS3_GAME folder>
set -euo pipefail
DIR="$1"
[ -d "$DIR" ] || exit 0
find "$DIR" -type f -name '*.66600' -print0 | while IFS= read -r -d '' FIRST; do
    BASE="${FIRST%.66600}"
    [ -e "$BASE" ] && continue
    PARTS=(); TOTAL=0
    for i in $(seq -w 0 99); do
        P="$BASE.666$i"
        [ -f "$P" ] || break
        PARTS+=("$P"); TOTAL=$((TOTAL + $(stat -c %s "$P")))
    done
    echo "Joining the ${#PARTS[@]} parts of $BASE (a FAT32 dump splits files over 4 GB). This takes a minute, once."
    if ! cat "${PARTS[@]}" > "$BASE.joining" || [ "$(stat -c %s "$BASE.joining")" != "$TOTAL" ]; then
        rm -f "$BASE.joining"
        echo "Could not join the parts of $BASE: it needs $(( (TOTAL + 1073741823) / 1073741824 )) GB free on that drive." >&2
        exit 1
    fi
    mv "$BASE.joining" "$BASE"
    rm -f "${PARTS[@]}"
done
