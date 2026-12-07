"""Example geometry mod: stretch Kanaloa Bay's palm trees to 2.5x their height.

Run once (needs only Python 3):

    python mods/example_tall_palms/build.py [--scale 2.5] [--match palm] [--disc <PS3_GAME/USRDIR>]

It pulls worlds/track_happy_jungle.rpk out of ms2.psarc, exports every mesh
whose name contains --match as OBJ, scales the y (up) of each vertex, and
imports the OBJs back into files/worlds/track_happy_jungle.rpk, where the mod
loader picks it up. To do your own geometry mod, edit the exported OBJs in
Blender instead of scale_obj() (see mods/README.md for the export settings).
"""
import argparse, os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
import find_disc  # noqa: E402
RPK = "worlds/track_happy_jungle.rpk"


def run(*args):
    subprocess.run([sys.executable, *args], check=True, stdout=subprocess.DEVNULL)


def scale_obj(path, sy):
    """Multiply every vertex's y by sy. Normals tilt the other way (x, z grow relative to y)."""
    out = []
    for line in open(path):
        p = line.split()
        if p and p[0] == "v":
            x, y, z = map(float, p[1:4])
            line = f"v {x:.6f} {y * sy:.6f} {z:.6f}\n"
        elif p and p[0] == "vn":
            x, y, z = map(float, p[1:4])
            line = f"vn {x:.4f} {y / sy:.4f} {z:.4f}\n"      # importer renormalises
        out.append(line)
    open(path, "w").writelines(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--scale", type=float, default=2.5, help="height multiplier")
    ap.add_argument("--match", default="palm", help="text in the mesh names to stretch")
    ap.add_argument("--disc", default=find_disc.usrdir(ROOT))
    a = ap.parse_args()

    psarc = os.path.join(a.disc, "ms2.psarc")
    if not os.path.isfile(psarc):
        sys.exit(f"no ms2.psarc in {a.disc}; pass --disc <PS3_GAME/USRDIR>")
    work = tempfile.mkdtemp(prefix="tallpalms_")
    try:
        run(os.path.join(TOOLS, "psarc_extract.py"), psarc, "--out", work, RPK)
        src = os.path.join(work, RPK)
        objs = os.path.join(work, "obj")
        run(os.path.join(TOOLS, "rpk_mesh.py"), src, "--export", objs, a.match)
        files = [f for f in os.listdir(objs) if re.match(r"[0-9a-f]{16}_.*\.obj$", f)]
        if not files:
            sys.exit(f"no mesh names contain '{a.match}'")
        for f in files:
            scale_obj(os.path.join(objs, f), a.scale)
        dst = os.path.join(HERE, "files", RPK)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        run(os.path.join(TOOLS, "rpk_mesh.py"), src, "--import", objs, dst)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"wrote {os.path.relpath(dst, ROOT)}: {len(files)} '{a.match}' meshes, {a.scale}x taller")


if __name__ == "__main__":
    main()
