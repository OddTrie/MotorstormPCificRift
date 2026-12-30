"""Player side: rebuild the lifted SPU code in spu/ from the player's own
decrypted EBOOT.elf. Nothing lifted from the game ships with the installer.

  1. Rebuild spu/images/*.elf from spu_recipe.json (EBOOT offsets + hashes).
  2. Lift each image to spu/<name>/spu_recomp.c with build_spu_workloads.py.
     The shipped spu/spu_workloads.c (fingerprints and names only) is kept.
  3. Lift the WWS job modules with lift_jobmods.py.
  4. Re-apply the port's own edits from spu_patches.json (lines to insert; needs the
     shipped spu/edgezlib_hle.h).
  5. Lift FMOD's DSP plugins with lift_fmod_dsp.py.
  6. Tag the lifted functions with SPU_FN (spu_fn_abi.py); make constant-target
     indirect branches direct (spu_const_ib.py).
  7. Check every generated file against spu_hashes.json.
  8. Turn it all into functions with local registers, in spu_native/ (spu_native.py); this is what the build compiles.

    python regen_spu.py <root> <EBOOT.elf> <sdk tools dir>
"""
import hashlib, json, os, runpy, shutil, subprocess, sys

def sha(p):
    # Line endings differ by host (CRLF on Windows, LF on Linux); hash the LF form.
    with open(p, "rb") as f:
        return hashlib.sha256(f.read().replace(b"\r\n", b"\n")).hexdigest()

def tool(tools, script, *args):
    boot = ("import sys,runpy,os; T=sys.argv[1]; sys.path.insert(0,T); "
            "sys.argv=[os.path.join(T,sys.argv[2])]+sys.argv[3:]; "
            "runpy.run_path(sys.argv[0], run_name='__main__')")
    r = subprocess.run([sys.executable, "-I", "-X", "utf8", "-c", boot, tools, script, *args])
    if r.returncode:
        sys.exit(f"{script} failed ({r.returncode})")

def main(root, elf, tools):
    here = os.path.dirname(os.path.abspath(__file__))
    recipe = json.load(open(os.path.join(here, "spu_recipe.json")))
    spu = os.path.join(root, "spu")
    imgs = os.path.join(spu, "images")
    os.makedirs(imgs, exist_ok=True)
    e = open(elf, "rb").read()
    for name, im in recipe["images"].items():
        b = bytearray()
        for s in im["segments"]:
            b += bytes.fromhex(s["hex"]) if "hex" in s else e[s["off"]:s["off"] + s["len"]]
        if hashlib.sha256(b).hexdigest() != im["sha256"]:
            sys.exit(f"{name}: does not match (is this the BCES00129 EBOOT?)")
        open(os.path.join(imgs, name), "wb").write(b)
    print("STEP SPU images rebuilt", flush=True)

    keep = os.path.join(spu, "spu_workloads.c")
    saved = open(keep, "rb").read() if os.path.exists(keep) else None
    tmp = os.path.join(spu, "_registry_unused.c")
    tool(tools, "build_spu_workloads.py", "--images", imgs, "--lifted", spu, "--out", tmp, "--relift")
    os.remove(tmp)
    if saved is not None:
        open(keep, "wb").write(saved)
    print("STEP SPU images lifted", flush=True)

    tool(tools, "lift_jobmods.py", "--engine-elf", elf, "--out", spu,
         "--register", os.path.join(spu, "jobmods_register.c"), "--symbol-prefix", "mspr")
    print("STEP SPU job modules lifted", flush=True)

    # Hand-picked hot loop: rewrite one lifted function as a native register loop.
    jm = os.path.join(spu, "jobmod_48b4ef089938_e0D70", "spu_recomp.c")
    tmpd = os.path.join(spu, "_plain"); os.makedirs(tmpd, exist_ok=True)
    plain, inc = os.path.join(tmpd, "spu_recomp.c"), os.path.join(tmpd, "loop.inc")
    shutil.copyfile(jm, plain)
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "integrate-native-loop.py"), plain, jm, inc])
    shutil.rmtree(tmpd)
    if r.returncode:
        sys.exit("native loop step failed")
    print("STEP SPU hot loop optimised", flush=True)

    # The port's own edits: {file: [[line number to insert after, [lines]], ...]}.
    for path, edits in json.load(open(os.path.join(here, "spu_patches.json"))).items():
        f = os.path.join(spu, path)
        with open(f, "rb") as h:
            old = h.read().replace(b"\r\n", b"\n").decode().split("\n")
        new, at = [], 0
        for line, add in edits:
            new += old[at:line] + add
            at = line
        with open(f, "wb") as h:
            h.write("\n".join(new + old[at:]).encode())
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "lift_fmod_dsp.py"), spu, elf, tools])
    if r.returncode:
        sys.exit("lift_fmod_dsp.py failed")
    print("STEP SPU sound modules lifted", flush=True)
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "integrate-snd-native.py"), spu])
    if r.returncode:
        sys.exit("integrate-snd-native.py failed")

    # Lifted functions use the SysV calling convention on Win64 (spu_fn_abi.py).
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "spu_fn_abi.py"), spu])
    if r.returncode:
        sys.exit("spu_fn_abi.py failed")
    # Indirect branches to a constant target become direct (spu_const_ib.py).
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "spu_const_ib.py"), spu])
    if r.returncode:
        sys.exit("spu_const_ib.py failed")

    want = json.load(open(os.path.join(here, "spu_hashes.json")))
    bad = [p for p, h in want.items()
           if not os.path.exists(os.path.join(spu, p)) or sha(os.path.join(spu, p)) != h]
    if bad:
        print("These lifted files differ from the tested build:", *bad[:20], sep="\n  ")
        sys.exit(1)
    print(f"STEP SPU code checked ({len(want)} files)", flush=True)
    r = subprocess.run([sys.executable, "-I", os.path.join(here, "spu_native.py"), spu, os.path.join(root, "spu_native")])
    if r.returncode:
        sys.exit("spu_native.py failed")
    print("STEP SPU code converted", flush=True)

if __name__ == "__main__":
    main(*sys.argv[1:4])
