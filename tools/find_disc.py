"""Find the game's PS3_GAME/USRDIR folder for mod build scripts.

An install keeps the disc where its installer left it: game/disc_tree.txt (Linux) or
disc.txt (Windows) names the disc folder, its PS3_DISC.SFB or PS3_GAME; a .iso install
copies PS3_GAME into game/disc. A source checkout uses analysis/disc-extracted.

    from find_disc import usrdir
    ap.add_argument("--disc", default=usrdir(ROOT))
"""
import os


def usrdir(root):
    """The first candidate holding ms2.psarc, else the source-checkout path (for the error message)."""
    cands = []
    for txt in ("game/disc_tree.txt", "disc.txt"):
        p = os.path.join(root, *txt.split("/"))
        if os.path.isfile(p):
            with open(p, encoding="utf-8-sig", errors="replace") as f:
                cands += [line.strip() for line in f if line.strip()]
    cands += [os.path.join(root, "game", "disc"), os.path.join(root, "analysis", "disc-extracted")]
    for c in cands:
        for d in (c, os.path.dirname(c)):
            for u in (os.path.join(d, "PS3_GAME", "USRDIR"), os.path.join(d, "USRDIR")):
                if os.path.isfile(os.path.join(u, "ms2.psarc")):
                    return u
    return os.path.join(root, "analysis", "disc-extracted", "PS3_GAME", "USRDIR")
