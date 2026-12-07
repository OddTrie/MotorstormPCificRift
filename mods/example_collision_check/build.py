"""Example Lua memory check: prove the game loaded a geometry mod's collision.

Run after building the mod you want to check (example_tall_palms by default):

    python mods/example_collision_check/build.py [--rpk <modded .rpk>] [--match palm] [--disc <PS3_GAME/USRDIR>]

It pulls the original worlds/track_happy_jungle.rpk out of ms2.psarc, compares its
Havok collision with the modded pack's, and writes expect.lua: where each matching
rigid body and collision shape sits in the Havok data section, which shape each
body should point to, and every float that differs (original and modded value).
main.lua then searches guest memory for that data once the track is loaded.
"""
import argparse, os, shutil, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS = os.path.join(ROOT, "tools")
RPK = "worlds/track_happy_jungle.rpk"
sys.path.insert(0, TOOLS)
import rpk_inspect, rpk_havok  # noqa: E402

CHILD = {"hkpMoppBvTreeShape": [52], "hkpConvexTransformShape": [24], "hkpConvexTranslateShape": [24]}


def load(path):
    data = bytearray(open(path, "rb").read())
    _, entries = rpk_inspect.parse(bytes(data))
    h = rpk_havok.find(data, entries)
    if not h:
        sys.exit(f"no Havok collision in {path}")
    return h


def shapes(h, ref, out):
    """ref and every shape below it, as [(ref, class name)]."""
    cn = h.objs.get(ref)
    out.append((ref, cn))
    for k in CHILD.get(cn, []):
        shapes(h, h.ptr[(ref[0], ref[1] + k)], out)
    if cn == "hkpListShape":
        arr = h.ptr[(ref[0], ref[1] + 24)]
        for i in range(h.i32(ref, 28)):
            shapes(h, h.ptr[(arr[0], arr[1] + 16 * i)], out)
    return out


def lua_bytes(b):
    return '"' + "".join("\\x%02x" % c for c in b) + '"'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--rpk", default=os.path.join(ROOT, "mods", "example_tall_palms", "files", RPK),
                    help="the modded pack to check")
    ap.add_argument("--match", default="palm", help="text in the rigid body names to check")
    ap.add_argument("--disc", default=os.path.join(ROOT, "analysis", "disc-extracted", "PS3_GAME", "USRDIR"))
    a = ap.parse_args()

    if not os.path.isfile(a.rpk):
        sys.exit(f"no {a.rpk}; build that mod first (python mods/example_tall_palms/build.py)")
    psarc = os.path.join(a.disc, "ms2.psarc")
    if not os.path.isfile(psarc):
        sys.exit(f"no ms2.psarc in {a.disc}; pass --disc <PS3_GAME/USRDIR>")
    work = tempfile.mkdtemp(prefix="colcheck_")
    try:
        subprocess.run([sys.executable, os.path.join(TOOLS, "psarc_extract.py"), psarc, "--out", work, RPK],
                       check=True, stdout=subprocess.DEVNULL)
        ho = load(os.path.join(work, RPK))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    hm = load(a.rpk)
    if ho.sec != hm.sec or set(ho.objs) != set(hm.objs):
        sys.exit("the packs' Havok layouts differ; this check needs a pack made by rpk_mesh --import")

    bodies, words, sec = [], {}, None
    for (ref, name, shp), (_, _, shp_o) in zip(hm.bodies(), ho.bodies()):
        if a.match.lower() not in name.lower() or shp is None:
            continue
        sec = ref[0]
        bodies.append((name, ref[1], shp[1], shp_o[1]))
        for sref, cn in shapes(hm, shp, []):
            for k in range(16, 112, 4):                  # in-object fields after the header, skipping pointers
                if (sref[0], sref[1] + k) in hm.ptr:
                    continue
                o, m = ho.d[ho.at(sref, k):ho.at(sref, k) + 4], hm.d[hm.at(sref, k):hm.at(sref, k) + 4]
                if o != m:
                    words[sref[1] + k] = (cn, struct.unpack(">f", o)[0], struct.unpack(">f", m)[0])
    if not words:
        sys.exit(f"no collision differs for bodies matching '{a.match}'")

    # Search key: the longest run of changed floats (in-place data, so it sits in memory as in the file).
    offs = sorted(words)
    best, i = (0, 0), 0
    while i < len(offs):
        j = i
        while j + 1 < len(offs) and offs[j + 1] == offs[j] + 4:
            j += 1
        if j - i > best[1] - best[0]:
            best = (i, j)
        i = j + 1
    s0, n = offs[best[0]], (best[1] - best[0] + 1) * 4
    sig_m = bytes(hm.d[hm.at((sec, s0)):hm.at((sec, s0)) + n])
    sig_o = bytes(ho.d[ho.at((sec, s0)):ho.at((sec, s0)) + n])

    L = ["-- Written by build.py: offsets are from the start of the Havok data section.",
         "return {",
         f"  sig_off = {s0},",
         f"  sig_mod = {lua_bytes(sig_m)},",
         f"  sig_orig = {lua_bytes(sig_o)},",
         "  bodies = {    -- name, body offset, shape it should point to, shape it pointed to before"]
    for name, b, s, so in bodies:
        L.append(f'    {{name = "{name}", off = {b}, shape_mod = {s}, shape_orig = {so}}},')
    L.append("  },")
    L.append("  words = {     -- offset, original float, modded float, shape class")
    for o in offs:
        cn, fo, fm = words[o]
        L.append(f'    {{{o}, {fo!r}, {fm!r}, "{cn}"}},')
    L.append("  },")
    L.append("}")
    open(os.path.join(HERE, "expect.lua"), "w", newline="\n").write("\n".join(L) + "\n")
    print(f"wrote {os.path.relpath(os.path.join(HERE, 'expect.lua'), ROOT)}: "
          f"{len(bodies)} '{a.match}' bodies, {len(words)} changed collision floats")


if __name__ == "__main__":
    main()
