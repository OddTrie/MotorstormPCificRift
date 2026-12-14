"""Player side: rebuild recompiled/ (the lifted PPU code) from the player's own
decrypted EBOOT.elf. Nothing lifted from the game ships with the installer.

  1. Lift with ppu_lifter.py (functions/imports JSON ship; they hold addresses only).
  2. Generate the HLE NID table with gen_hle_nids.py.
  3. Re-apply the port's five hand edits (inline helpers, 60 fps ring gate, lock diag, Options entry,
     driving-control getters).
  4. Check every file against ppu_hashes.json.

    python regen_ppu.py <root> <EBOOT.elf> <sdk tools dir> <ps3recomp tools dir>
    python regen_ppu.py --hash <root>     (developer: write ppu_hashes.json from recompiled/)
"""
import hashlib, json, os, re, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
HASHES = os.path.join(HERE, "ppu_hashes.json")
NIDS = "ppu_hle_nids.cpp"

def sha(p):
    # Line endings normalised: the lifter writes CRLF on Windows and LF on Linux.
    with open(p, "rb") as f:
        return hashlib.sha256(f.read().replace(b"\r\n", b"\n")).hexdigest()

def tool(tools, script, *args):
    boot = ("import sys,runpy,os; T=sys.argv[1]; sys.path.insert(0,T); "
            "sys.argv=[os.path.join(T,sys.argv[2])]+sys.argv[3:]; "
            "runpy.run_path(sys.argv[0], run_name='__main__')")
    r = subprocess.run([sys.executable, "-I", "-X", "utf8", "-c", boot, tools, script, *args])
    if r.returncode:
        sys.exit(f"{script} failed ({r.returncode})")

def edit(path, fn):
    with open(path, "rb") as f:
        s = f.read().decode("latin-1").replace("\r\n", "\n")
    t = fn(s)
    if t == s:
        sys.exit(f"patch did not apply to {os.path.basename(path)}")
    with open(path, "wb") as f:
        f.write(t.encode("latin-1"))

def once(s, old, new):
    if s.count(old) != 1:
        sys.exit(f"patch anchor found {s.count(old)} times: {old[:60]!r}")
    return s.replace(old, new)

AI_BLOCK = (
    "/* PPU_AI: the lifted PPU TUs build at -O1, where clang left these helpers\n"
    " * as out-of-line calls (vm_read32_mm alone was ~4% of the race main thread).\n"
    " * Each is a range check, a load or store and a bswap: force them inline. */\n"
    "#if defined(__clang__) || defined(__GNUC__)\n"
    "#define PPU_AI static inline __attribute__((always_inline))\n"
    "#else\n"
    "#define PPU_AI static __forceinline\n"
    "#endif\n")

def patch_header(s):
    anchor = "typedef struct ppu_mm {"
    i = s.index(anchor)
    s = s[:i] + AI_BLOCK + s[i:]
    return re.sub(r"(?m)^static inline (?=\w+\s+vm_(?:mm_in|mm_ok|mm_st_ok|(?:read|write)(?:8|16|32|64)_(?:mm|inl))\s*\()",
                  "PPU_AI ", s)

def patch_ring(s):
    s = once(s, "void func_0039E60C(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
             "extern \"C\" int motorstorm_ring_spawn_skip(ppu_context* ctx);\n"
             "void func_0039E60C(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
             "    if (motorstorm_ring_spawn_skip(ctx)) return; /* fps60 ring spawn gate (src/main.cpp) */\n")
    return s

def patch_menu(s):
    return once(s, "void func_005BF6D0(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
                "extern \"C\" void ms_menu_layout(ppu_context* ctx);\n"
                "void func_005BF6D0(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
                "    ms_menu_layout(ctx); /* PCIFIC entry in Options (src/settings_menu.cpp) */\n")

# The JoyStickControls getters (steer, yaw, weight shift, brake, accelerate,
# handbrake) call ms_autopilot_axis (src/autopilot.cpp). With the autopilot and
# the wheel off it only records that the game is reading the player's driving
# controls, which tells the keyboard a race is on when the front-end mode word
# says otherwise (GitHub #19). It also feeds the steering wheel (MS_WHEEL).
DRIVE_GETTERS = (("007DE508", 5), ("007DE538", 4), ("007DE568", 3),
                 ("007DE598", 2), ("007DE5C8", 1), ("007DE5F8", 0))

def patch_drive(s):
    for i, (addr, slot) in enumerate(DRIVE_GETTERS):
        head = f"void func_{addr}(ppu_context* ctx) {{\n    PPU_MM_SNAP\n"
        decl = "extern \"C\" int ms_autopilot_axis(ppu_context* ctx, int slot);\n" if i == 0 else ""
        s = once(s, head, decl + head +
                 f"    if (ms_autopilot_axis(ctx, {slot})) return; /* MS_AUTOPILOT (src/autopilot.cpp) */\n")
    return s

def patch_lock(s):
    a = s.index("void func_004B63E0(ppu_context* ctx) {")
    b = s.index("\nvoid func_004B63F0(ppu_context* ctx) {", a)
    body = s[a:b]
    body = once(body, "        ctx->gpr[0] = (int64_t)(int32_t)(0);\n        vm_write32(ctx->gpr[3] + 0x0, ctx->gpr[0]);\n",
                "        ctx->gpr[0] = (int64_t)(int32_t)(0);\n        lockdiag_rel(ctx);\n        vm_write32(ctx->gpr[3] + 0x0, ctx->gpr[0]);\n")
    s = s[:a] + body + s[b:]
    a = s.index("void func_004B63F0(ppu_context* ctx) {")
    b = s.index("\nvoid func_004B64F0(ppu_context* ctx) {", a)
    s = s[:a] + once(s[a:b], "loc_004B64D4:\n", "loc_004B64D4:\n        lockdiag_acq(ctx);\n") + s[b:]
    first = s.index("\n") + 1
    # declarations go after the file's leading #include lines
    m = list(re.finditer(r"(?m)^#include .*\n", s[:4000]))
    at = m[-1].end() if m else first
    return s[:at] + "extern \"C\" void lockdiag_acq(ppu_context* ctx);\nextern \"C\" void lockdiag_rel(ppu_context* ctx);\n" + s[at:]

def main(root, elf, sdk_tools, src_tools):
    out = os.path.join(root, "recompiled")
    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)
    an = os.path.join(root, "analysis")
    print("STEP Lifting the PPU code (about 6 minutes)", flush=True)
    tool(sdk_tools, "ppu_lifter.py", elf,
         "--functions", os.path.join(an, "EBOOT.functions.json"),
         "--hle-stubs", os.path.join(an, "EBOOT.imports.json"),
         "--chunk-lines", "150000", "--output", out)
    print("STEP PPU code lifted", flush=True)
    tool(src_tools, "gen_hle_nids.py", "--all", "--out", os.path.join(out, "ppu_hle_nids.cpp"))
    patch_dir(out)
    verify(out)

def patch_dir(out):
    edit(os.path.join(out, "ppu_recomp.h"), patch_header)
    # The function edits: find the chunk that holds each function (chunking is stable, but look anyway).
    for fn, patch in (("void func_0039E60C(ppu_context* ctx) {", patch_ring),
                      ("void func_005BF6D0(ppu_context* ctx) {", patch_menu),
                      ("void func_004B63E0(ppu_context* ctx) {", patch_lock),
                      ("void func_007DE508(ppu_context* ctx) {", patch_drive)):
        hit = [n for n in sorted(os.listdir(out)) if n.endswith(".cpp") and fn in open(os.path.join(out, n), encoding="latin-1").read()]
        if len(hit) != 1:
            sys.exit(f"{fn}: found in {len(hit)} files")
        edit(os.path.join(out, hit[0]), patch)

def verify(out):
    want = json.load(open(HASHES))
    want.pop(NIDS, None)  # built from our own runtime sources, not the game
    missing = [n for n in want if not os.path.exists(os.path.join(out, n))]
    if missing:
        sys.exit(f"recompiled/ is missing {len(missing)} files ({', '.join(missing[:5])})")
    bad =[n for n, h in want.items() if sha(os.path.join(out, n)) != h]
    extra = set(os.listdir(out)) - set(want) - {NIDS}
    if bad or extra:
        sys.exit(f"recompiled/ does not match: {len(bad)} differ ({', '.join(bad[:5])}), {len(extra)} extra")
    print(f"STEP PPU code checked ({len(want)} files)", flush=True)

if __name__ == "__main__":
    if sys.argv[1:2] == ["--hash"]:
        d = os.path.join(sys.argv[2], "recompiled")
        json.dump({n: sha(os.path.join(d, n)) for n in sorted(os.listdir(d))}, open(HASHES, "w"), indent=0)
        print("wrote", HASHES)
    elif len(sys.argv) == 5:
        main(*sys.argv[1:])
    else:
        sys.exit(__doc__)
