"""Player side: rebuild recompiled/ (the lifted PPU code) from the player's own
decrypted EBOOT.elf. Nothing lifted from the game ships with the installer.

  1. Lift with ppu_lifter.py (functions/imports JSON ship; they hold addresses only).
  2. Generate the HLE NID table with gen_hle_nids.py.
  3. Re-apply the port's hand edits (inline helpers, FASTMEM paths, 60 fps ring gate, lock diag, Options entry,
     driving-control getters, keyframe player, NaN collision boxes, menu fades).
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
    s = re.sub(r"(?m)^static inline (?=\w+\s+vm_(?:mm_in|mm_ok|mm_st_ok|(?:read|write)(?:8|16|32|64)_(?:mm|inl))\s*\()",
                  "PPU_AI ", s)
    return patch_fastmem(s)

FASTMEM_BLOCK = (
    "/* PORT_PPU_FASTMEM (Windows x64 builds, CMake): no range check. The host\n"
    " * reserves the whole 32-bit space and commits it on first touch. The first\n"
    " * page is read-only and the commit handler in main.cpp drops a store into it,\n"
    " * as vm_write* did, and a raw SPU (0xE0000000+ registers) refuses to start.\n"
    " * The gcm poll word keeps its compare, and the SPU-reserved line test stays.\n"
    " * x86 loads any alignment in one instruction, so the aligned/unaligned split\n"
    " * goes too. */\n"
    "#if defined(PORT_PPU_FASTMEM) && (defined(__x86_64__) || defined(_M_X64))\n"
    "#define PPU_FASTMEM 1\n"
    "#else\n"
    "#define PPU_FASTMEM 0\n"
    "#endif\n"
    "#ifdef __cplusplus\n"
    "extern \"C\" unsigned char g_spu_coh_bitmap[];   /* spu_coherency.c */\n"
    "#else\n"
    "extern unsigned char g_spu_coh_bitmap[];\n"
    "#endif\n")

FASTMEM_ST_OK = (
    "#if PPU_FASTMEM\n"
    "    /* The reserved-line bitmap as little-endian 32-bit words, the same bits. */\n"
    "    (void)m; (void)n;\n"
    "    { const uint32_t line = ea >> 7;\n"
    "      uint32_t w; memcpy(&w, g_spu_coh_bitmap + ((line >> 5) << 2), 4);\n"
    "      return !((w >> (line & 31)) & 1u); }\n"
    "#endif\n")

def fm_fn(head, body):
    return (head, head + "#if PPU_FASTMEM\n" + body + "#endif\n")

def patch_fastmem(s):
    ea = "    const uint32_t ea = (uint32_t)a;\n"
    def rd(bits):
        return fm_fn(f"PPU_AI uint{bits}_t vm_read{bits}_mm(const ppu_mm* m, uint64_t a)\n{{\n" + ea,
                     f"    return __builtin_bswap{bits}(__atomic_load_n((const uint{bits}_t*)(m->vb + ea), __ATOMIC_RELAXED));\n")
    def wr(bits):
        return fm_fn(f"PPU_AI void vm_write{bits}_mm(const ppu_mm* m, uint64_t a, uint{bits}_t v)\n{{\n" + ea,
                     f"    if (__builtin_expect(vm_mm_st_ok(m, ea, {bits // 8}), 1)) {{\n"
                     f"        __atomic_store_n((uint{bits}_t*)(m->vb + ea), __builtin_bswap{bits}(v), __ATOMIC_RELAXED); return; }}\n"
                     f"    vm_write{bits}(a, v); return;\n")
    ok = "PPU_AI int vm_mm_ok(const ppu_mm* m, uint32_t ea, uint32_t n)\n{\n"
    st = "PPU_AI int vm_mm_st_ok(const ppu_mm* m, uint32_t ea, uint32_t n)\n{\n"
    edits = [(ok, FASTMEM_BLOCK + ok + "#if PPU_FASTMEM\n    (void)m; (void)ea; (void)n; return 1;\n#endif\n"),
             (st, st + FASTMEM_ST_OK),
             rd(16), rd(64),
             fm_fn("PPU_AI uint32_t vm_read32_mm(const ppu_mm* m, uint64_t a)\n{\n" + ea,
                   "    if (__builtin_expect(ea != m->poll, 1))\n"
                   "        return __builtin_bswap32(__atomic_load_n((const uint32_t*)(m->vb + ea), __ATOMIC_RELAXED));\n"
                   "    return vm_read32(a);\n"),
             wr(16), wr(32), wr(64)]
    for old, new in edits:
        s = once(s, old, new)
    return s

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
# handbrake) call ms_autopilot_axis (src/drive_test.cpp). With the autopilot and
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
                 f"    if (ms_autopilot_axis(ctx, {slot})) return; /* MS_AUTOPILOT (src/drive_test.cpp) */\n")
    return s

# The drive test (MS_AUTOPILOT=1, src/drive_test.cpp) lets the game's own AI
# drive the local player: the race loop (func_0003FE90) gets the player added to
# its list of AI drivers to update, the AI count check (func_00040A24, and its
# second entry func_00040A28) reports one when there are none, the AI update
# (func_000ACD90) notes its arguments, and the Boost getter (func_007DE4C0)
# takes the AI's boost. Each hook does nothing unless MS_AUTOPILOT=1.
def fn_body(s, addr):
    a = s.index(f"void func_{addr}(ppu_context* ctx) {{")
    b = s.index("\nvoid func_", a + 10)
    return a, b

def patch_ai_loop(s):
    a, b = fn_body(s, "0003FE90")
    s = s[:a] + once(s[a:b], "        ctx->lr = 0x0003FF58; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);\n",
                     "        ctx->lr = 0x0003FF58; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);\n"
                     "        ms_autopilot_list(ctx); /* MS_AUTOPILOT (src/drive_test.cpp) */\n") + s[b:]
    s = once(s, "void func_0003FE90(ppu_context* ctx) {\n",
             "extern \"C\" void ms_autopilot_list(ppu_context* ctx);\nvoid func_0003FE90(ppu_context* ctx) {\n")
    return patch_ai_count(s, "00040A24")

def patch_ai_count(s, addr):
    a, b = fn_body(s, addr)
    s = s[:a] + once(s[a:b], "        ctx->ctr = (uint32_t)ctx->lr; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);\n"
                             "        ctx->gpr[2] = vm_read64(ctx->gpr[1] + 0x28);\n",
                     "        ctx->ctr = (uint32_t)ctx->lr; ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);\n"
                     "        ctx->gpr[2] = vm_read64(ctx->gpr[1] + 0x28);\n"
                     "        ctx->gpr[3] = ms_autopilot_ai_count(ctx); /* MS_AUTOPILOT (src/drive_test.cpp) */\n") + s[b:]
    return once(s, f"void func_{addr}(ppu_context* ctx) {{\n",
                f"extern \"C\" uint64_t ms_autopilot_ai_count(ppu_context* ctx);\nvoid func_{addr}(ppu_context* ctx) {{\n")

def patch_ai_count2(s):
    return patch_ai_count(s, "00040A28")

def patch_ai_update(s):
    return once(s, "void func_000ACD90(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
                "extern \"C\" void ms_autopilot_ai_update(ppu_context* ctx);\n"
                "void func_000ACD90(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
                "    ms_autopilot_ai_update(ctx); /* MS_AUTOPILOT (src/drive_test.cpp) */\n")

def patch_boost(s):
    return once(s, "void func_007DE4C0(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
                "extern \"C\" int ms_autopilot_boost(ppu_context* ctx);\n"
                "void func_007DE4C0(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
                "    if (ms_autopilot_boost(ctx)) return; /* MS_AUTOPILOT (src/drive_test.cpp) */\n")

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

# func_000E3600 plays a keyframe track: r29 = state (+4 time, +0xC rate), f11 = the new time, r30/r31 = last key.
# Past the last key it wraps (loop) or reflects (back and forth) the time and calls itself. On a back-and-forth
# track a time exactly on the last key reflects onto itself, so it called itself until the stack overflowed
# (0xC00000FD, a race crash about 1 in 80). Such a time now lands just before the last key, on the way back.
# A track or time that can never get inside the track (length 0, NaN, inf) ends with 2, "finished", as a play-once track does.
KEYS_END = "{ ctx->gpr[10] = (int64_t)(int32_t)(2); goto loc_000E39B0; } /* never inside the track */\n"

def patch_keys(s):
    a = s.index("void func_000E3600(ppu_context* ctx) {")
    b = s.index("\nvoid func_", a)
    body = s[a:b]
    loop = "        ctx->fpr[7] = ppu_fp_single(ppu_fsub(ctx->fpr[11], ctx->fpr[8]));\n        { float"
    swing = "        ctx->fpr[12] = ppu_fp_single(ppu_fadd(ctx->fpr[9], ctx->fpr[10]));\n        { float"
    body = once(body, loop, loop[:-len("        { float")] +
                "        if (!(ctx->fpr[8] > 0.0 && ctx->fpr[11] >= ctx->fpr[8] && ctx->fpr[7] < ctx->fpr[11])) " + KEYS_END +
                "        { float")
    body = once(body, swing, swing[:-len("        { float")] +
                "        if (!(ctx->fpr[9] > 0.0 && ctx->fpr[11] >= ctx->fpr[9] && -ctx->fpr[12] < ctx->fpr[11])) " + KEYS_END +
                "        if (!(ctx->fpr[12] < ctx->fpr[9])) ctx->fpr[12] = __builtin_nextafterf((float)ctx->fpr[9], 0.0f); /* exactly on the last key */\n"
                "        { float")
    return s[:a] + body + s[b:]

# The game's prefetch into its disk cache: skipped once the cache is full (ms_prefetch in ppu_fs.cpp).
def patch_prefetch(s):
    s = once(s, "void func_003C2270(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
             "extern \"C\" int ms_prefetch(ppu_context* ctx);\n"
             "void func_003C2270(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
             "    if (ms_prefetch(ctx)) return; /* the files are in the disk cache already */\n")
    return once(s, "void func_003C0890(ppu_context* ctx) {\n    PPU_MM_SNAP\n",
                "extern \"C\" void ms_prefetch_note(ppu_context* ctx);\n"
                "void func_003C0890(ppu_context* ctx) {\n    PPU_MM_SNAP\n"
                "    ms_prefetch_note(ctx);\n")

# func_0044D5E8 collects what lies in the grid cells around a set of points. For every cell it searches the whole
# list of cells already done, 4 bytes at a time (Razorback: 5% of the main thread). ms_cells_seen does all but the
# last entry of that search at once; the lifted loop does the last, so every register ends as it would have.
CELLS = '''static __attribute__((noinline)) void ms_cells_seen(ppu_context* ctx) {
    const int n = (int32_t)ctx->gpr[12] - 1;
    if (n < 4) return;
    const uint32_t* list = (const uint32_t*)(vm_base + (uint32_t)ctx->gpr[11]);
    const uint32_t cell = __builtin_bswap32((uint32_t)ctx->gpr[3]);
    uint32_t hit = 0;
    for (int i = 0; i < n; i++) hit |= (uint32_t)(list[i] == cell);
    if (hit) ctx->gpr[8] = 1;
    ctx->gpr[10] += (uint64_t)n; ctx->gpr[11] += 4 * (uint64_t)n;
}
'''

def patch_cells(s):
    head = "void func_0044D5E8(ppu_context* ctx) {\n"
    s = once(s, head, CELLS + head)
    return once(s, "loc_0044DAE0:\n", "loc_0044DAE0:\n        if (!ctx->gpr[10]) ms_cells_seen(ctx);\n")

# An object with no valid position (NaN) crashed the race: its collision box is 0x80000000 then, which is past the
# end mark (0xFFFF) of the physics engine's sorted lists, so the sort in func_00BD3E00 ran on through memory and
# overwrote the allocator (GitHub #7). The box is taken as 0 now, a value the sort can handle; valid boxes never
# get here. ms_box_ok keeps the last good state of each object, ms_box_bad puts it back (sys_timer.c).
def patch_sweep(s):
    at, regs = "loc_00BD3F14:\n", (22, 18, 16)
    big = " | ".join(f"(uint32_t)ctx->gpr[{r}]" for r in regs)
    s = once(s, "void func_00BD3E00(ppu_context* ctx) {\n", "extern \"C\" void ms_box_bad(ppu_context* ctx);\nextern \"C\" void ms_box_ok(uint32_t handle);\nvoid func_00BD3E00(ppu_context* ctx) {\n")
    return once(s, at, at + f"        if (__builtin_expect(({big}) > 0xFFFFu, 0)) {{\n            ms_box_bad(ctx);\n" +
                "".join(f"            if ((uint32_t)ctx->gpr[{r}] > 0xFFFFu) ctx->gpr[{r}] = 1;\n" for r in regs) +
                "        } else ms_box_ok(vm_read32(vm_read32(ctx->gpr[1] + 0x78)));\n")

# Menu pages fade in along keys for a set time (page +84), and the keys are read only up to that time (page +6C and the
# options' own +1C, which run together). At 30 FPS the steps of 33333 us land just short of the end; at 60 FPS those of
# 16667 us pass it, so the last step was never drawn and the last option stayed half see-through (GitHub #36).
# func_0057EA38 moves the page and all on it by f1 seconds: the step that would pass the end is cut to land on it
# (never past it, however it rounds; within 0.5 ms of the end the page counts as there and goes on as before).
def patch_fade(s):
    a = s.index("void func_0057EA38(ppu_context* ctx) {")
    b = s.index("\nvoid func_", a)
    step = "        ctx->fpr[31] = ctx->fpr[1];\n"
    load = "        { uint32_t tmp = vm_read32(ctx->gpr[4] + 0x%X); float ftmp; memcpy(&ftmp, &tmp, 4); ctx->fpr[%d] = ftmp; }\n"
    return s[:a] + once(s[a:b], step, step + load % (0x6C, 0) + load % (0x84, 2) +
        "        if (ctx->fpr[2] - ctx->fpr[0] > 0.0005 && ctx->fpr[0] + ctx->fpr[31] > ctx->fpr[2]) "
        "ctx->fpr[31] = __builtin_nextafterf((float)(ctx->fpr[2] - ctx->fpr[0]), 0.0f); /* the fade's last step */\n") + s[b:]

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
    # The lifted code -> ordinary C++ functions; this is what the build compiles.
    print("STEP Converting the PPU code to C++ (about 2 minutes)", flush=True)
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "ppu_native.py"), out, os.path.join(an, "EBOOT.functions.json"),
                        elf, os.path.join(root, "recompiled_native")], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode or ", 0 kept in the old form" not in r.stdout:
        sys.exit("Converting the PPU code failed:\n" + r.stdout[-3000:])
    print("STEP PPU code converted", flush=True)

# The game's screen shape (func_00437FA8): split screen gives every view the shape it is
# shown at (ms_aspect_get, src/main.cpp).
def patch_aspect(s):
    a, b = fn_body(s, "00437FA8"); body = s[a:b]
    for off in ("0x72E4", "0x72E0"):
        t = "{ uint32_t tmp = vm_read32(ctx->gpr[2] + %s); float ftmp; memcpy(&ftmp, &tmp, 4); ctx->fpr[1] = ftmp; }\n        return;" % off
        body = once(body, t, t.replace("return;", "ms_aspect_get(ctx);\n        return;"))
    return s[:a] + 'extern "C" void ms_aspect_get(ppu_context* ctx);\n' + body + s[b:]

# The camera's shake (func_00372E98) adds a jolt when the distance the vehicle moved in a frame changes, so every
# longer or shorter frame shook the view (ms_shake_rate, src/main.cpp).
def patch_shake(s):
    a, b = fn_body(s, "00372E98"); body = s[a:b]
    body = once(body, "    PPU_MM_SNAP\n", "    PPU_MM_SNAP\n        ms_shake_rate(ctx);\n")
    return s[:a] + 'extern "C" void ms_shake_rate(ppu_context* ctx);\n' + body + s[b:]

def patch_dir(out):
    edit(os.path.join(out, "ppu_recomp.h"), patch_header)
    # The function edits: find the chunk that holds each function (chunking is stable, but look anyway).
    for fn, patch in (("void func_0039E60C(ppu_context* ctx) {", patch_ring),
                      ("void func_005BF6D0(ppu_context* ctx) {", patch_menu),
                      ("void func_004B63E0(ppu_context* ctx) {", patch_lock),
                      ("void func_007DE508(ppu_context* ctx) {", patch_drive),
                      ("void func_0003FE90(ppu_context* ctx) {", patch_ai_loop),
                      ("void func_00040A28(ppu_context* ctx) {", patch_ai_count2),
                      ("void func_000ACD90(ppu_context* ctx) {", patch_ai_update),
                      ("void func_007DE4C0(ppu_context* ctx) {", patch_boost),
                      ("void func_000E3600(ppu_context* ctx) {", patch_keys),
                      ("void func_0057EA38(ppu_context* ctx) {", patch_fade),
                      ("void func_0044D5E8(ppu_context* ctx) {", patch_cells),
                      ("void func_003C2270(ppu_context* ctx) {", patch_prefetch),
                      ("void func_00437FA8(ppu_context* ctx) {", patch_aspect),
                      ("void func_00372E98(ppu_context* ctx) {", patch_shake),
                       ("void func_00BD3E00(ppu_context* ctx) {", patch_sweep)):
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
