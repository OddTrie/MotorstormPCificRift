"""Example texture mod: turn Kanaloa Bay's greenery autumn orange.

Run once (needs only Python 3):

    python mods/example_autumn_jungle/build.py [--disc <PS3_GAME/USRDIR>]

It pulls worlds/track_happy_jungle.rpk out of ms2.psarc, exports the foliage
textures as DDS, recolours them, and packs the result into
files/worlds/track_happy_jungle.rpk, where the mod loader picks it up.

The recolour works directly on the compressed DXT blocks: each block's two
RGB565 end colours are hue-shifted, nothing is re-encoded. To do your own
texture mod, replace recolour() with anything that writes a DDS (for example,
edit the exported files in Paint.NET/GIMP and skip straight to rpk_pack).
"""
import argparse, colorsys, os, re, shutil, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
import find_disc  # noqa: E402
RPK = "worlds/track_happy_jungle.rpk"

# Foliage colour maps. Normal maps (_n, _nm, norm) are left alone.
FOLIAGE = re.compile(r"palm|leaf|leaves|fol\d|fern|bush|grass|plant|treegroup|undergrowth|vine|distant_trees|moss", re.I)
NORMAL = re.compile(r"(_n|_nm|_norm\w*)\.dds$|normal", re.I)

TARGET_HUE = 28 / 360     # orange
GREEN = (50 / 360, 190 / 360)


def run(*args):
    subprocess.run([sys.executable, *args], check=True, stdout=subprocess.DEVNULL)


def shift565(c):
    r, g, b = (c >> 11) / 31, ((c >> 5) & 63) / 63, (c & 31) / 31
    h, s, v = colorsys.rgb_to_hsv(r, g, b)
    if not (GREEN[0] <= h <= GREEN[1]) or s < 0.12:
        return c
    r, g, b = colorsys.hsv_to_rgb(TARGET_HUE, min(1.0, s * 1.15), v)
    return (round(r * 31) << 11) | (round(g * 63) << 5) | round(b * 31)


def fix_block(d, p, dxt1):
    """Recolour one 8-byte colour block at d[p], keeping its DXT1 mode."""
    c0, c1, idx = struct.unpack_from("<HHI", d, p)
    n0, n1 = shift565(c0), shift565(c1)
    if (n0, n1) == (c0, c1):
        return
    if dxt1:
        four = c0 > c1                      # 4-colour mode, else 3-colour + transparent
        if four and n0 == n1:
            n1 = n1 - 1 if n1 else n1 + 1
            if n0 < n1: n0, n1 = n1, n0
        if four != (n0 > n1) and n0 != n1:
            n0, n1 = n1, n0                 # swap ends, then remap indices to match
            out = 0
            for i in range(16):
                v = (idx >> (2 * i)) & 3
                v = v ^ 1 if four or v < 2 else v
                out |= v << (2 * i)
            idx = out
    struct.pack_into("<HHI", d, p, n0, n1, idx)


def recolour(src, dst):
    d = bytearray(open(src, "rb").read())
    h, w = struct.unpack_from("<II", d, 12)
    mips = max(1, struct.unpack_from("<I", d, 28)[0])
    four = bytes(d[84:88])
    if four not in (b"DXT1", b"DXT3", b"DXT5"):
        return False
    bs = 8 if four == b"DXT1" else 16
    pos = 128
    for _ in range(mips):
        n = max(1, (w + 3) // 4) * max(1, (h + 3) // 4)
        for i in range(n):
            fix_block(d, pos + i * bs + bs - 8, four == b"DXT1")
        pos += n * bs
        w, h = max(1, w >> 1), max(1, h >> 1)
    open(dst, "wb").write(d)
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--disc", default=find_disc.usrdir(ROOT),
                    help="the game's PS3_GAME/USRDIR folder")
    a = ap.parse_args()
    psarc = os.path.join(a.disc, "ms2.psarc")
    if not os.path.isfile(psarc):
        sys.exit(f"no ms2.psarc in {a.disc}; pass --disc <PS3_GAME/USRDIR>")

    work = tempfile.mkdtemp(prefix="autumn_")
    try:
        print("extracting", RPK)
        run(os.path.join(TOOLS, "psarc_extract.py"), psarc, "--out", work, RPK)
        rpk = os.path.join(work, RPK)
        tex, out = os.path.join(work, "tex"), os.path.join(work, "out")
        os.makedirs(out)
        print("exporting textures")
        run(os.path.join(TOOLS, "rpk_inspect.py"), rpk, "--dds", tex)

        n = 0
        for f in sorted(os.listdir(tex)):
            name = f[17:]                   # strip "<16 hex id>_"
            if FOLIAGE.search(name) and not NORMAL.search(name):
                if recolour(os.path.join(tex, f), os.path.join(out, f)):
                    n += 1
        print(f"recoloured {n} textures")

        dst = os.path.join(HERE, "files", *RPK.split("/"))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        run(os.path.join(TOOLS, "rpk_pack.py"), rpk, dst, out)
        print("wrote", os.path.relpath(dst, ROOT))
        print("enable 'example_autumn_jungle' in the F10 menu (or mods/mods.toml) and race at Kanaloa Bay")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
