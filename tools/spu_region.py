"""Native SPU regions: one host function per hot lifted SPU loop nest.

The lifter emits one C function per SPU basic-block group; a guest loop is a
ring of functions that tail-call each other (SPU_DIRECT), with every SPU
register in ctx->gpr[] memory. clang must store and reload each register at
every transfer, and cannot see that a shuffle mask set before the loop is a
constant. A region merges every function reachable from an entry by direct
branches into ONE function:

  - each member function body becomes a labelled block; an SPU_DIRECT to a
    member becomes a goto (after the same checks SPU_DIRECT makes, so an exit
    to the trampoline happens exactly where the lifted code would take it);
  - calls (brsl) to pure leaf functions (only register/LS work and SPU_RET)
    are inlined; spu_drain_call would return at once for them;
  - the registers the region touches live in u128 locals; ctx->gpr[] is
    written back (spill) before anything that can see it (exits, other calls)
    and reloaded after calls;
  - LS accesses go through the LS base pointer held in a local.

The entry function keeps its name (it is what callers and the dispatch table
use); its old body becomes <name>__lifted. SPU_REGION=0 runs the lifted code,
SPU_REGION=2 runs both on the same state and compares registers, LS, pc and
the pending transfer (spu_region_verify, runtime/spu/spu_drain.c).

Usage: python tools/spu_region.py <spu_recomp.c> <entry hex> [<entry hex> ...]
Writes in place; keeps <file>.preregion (a rerun starts from it).
"""
import os, re, shutil, sys

HEAD = re.compile(r"^void (\w+_spu_func_([0-9A-Fa-f]+))\(spu_context\* ctx\) \{\s*$")
GPR = re.compile(r"ctx->gpr\[(\d+)\]")
WR = re.compile(r"ctx->gpr\[(\d+)\]\s*=(?!=)")
DIRECT = re.compile(r"SPU_DIRECT\(ctx, 0x([0-9A-Fa-f]+), (\w+)\);")
CALL = re.compile(r"^\s*ctx->gpr\[0\] = spu_link\(0x([0-9A-Fa-f]+)\); \{ int32_t _si = \(int32_t\)ctx->image_id; "
                  r"ctx->host_depth\+\+; (\w+)\(ctx\); spu_drain_call\(ctx, 0x\1\); ctx->host_depth--; "
                  r"spu_img_restore\(ctx, _si\); \}\s*$")
LS_RD = "spu_ls_read128(ctx, "
LS_WR = "spu_ls_write128(ctx, "
LABEL = re.compile(r"^\s*(loc_[0-9A-Fa-f]+):\s*$")


def parse(lines):
    fns, order, i = {}, [], 0
    while i < len(lines):
        m = HEAD.match(lines[i])
        if m:
            j = i + 1
            while not lines[j].startswith("}"):
                j += 1
            a = int(m.group(2), 16)
            fns[a] = dict(name=m.group(1), body=lines[i + 1:j], start=i, end=j)
            order.append(a)
            i = j
        i += 1
    return fns, order


def other_ctx(s):
    """ctx used for anything but a gpr or an LS access."""
    s = GPR.sub("", s).replace(LS_RD, "").replace(LS_WR, "")
    return re.search(r"\bctx\b", s) is not None


def is_leaf(fn):
    for ln in fn["body"]:
        s = ln.strip()
        if "SPU_RET(ctx)" in s:
            s = s.replace("SPU_RET(ctx);", "")
        if "SPU_DIRECT" in s or "SPU_RET" in s or other_ctx(s):
            return False
        if re.search(r"ctx->gpr\[0\]\s*=(?!=)", ln):
            return False
    return True


def closure(fns, entry):
    seen, todo = [], [entry]
    while todo:
        a = todo.pop()
        if a in seen or a not in fns:
            continue
        seen.append(a)
        for ln in fns[a]["body"]:
            for t, _ in DIRECT.findall(ln):
                todo.append(int(t, 16))
    return sorted(seen)


def L(n):
    return f"_r{n}"


def subst(s):
    s = GPR.sub(lambda m: L(m.group(1)), s)
    return s.replace(LS_RD, "RG_LD(").replace(LS_WR, "RG_ST(")


def build(fns, entry, maxfn):
    members = closure(fns, entry)
    if len(members) > maxfn:
        sys.exit(f"region 0x{entry:X}: {len(members)} functions (> {maxfn})")
    mem = set(members)
    # Expand: member bodies with leaf calls inlined. Each item: (kind, text).
    #   ("code", line)   register/LS work (rewritten to locals)
    #   ("label", name)  ("raw", line) ctx-meta line that does not touch gprs
    #   ("jump", a, fn)  SPU_DIRECT, ("ret",) SPU_RET, ("sync", line) anything else
    items, ninl, impure = [], 0, []
    order = [entry] + [a for a in members if a != entry]

    def emit_stmt(stmt, pre, ret_label):
        """stmt is the text inside an `if (C) { ... }` or a bare `{ ... }`."""
        s = stmt.strip()
        m = DIRECT.fullmatch(s)
        if m:
            items.append(("jump", pre, int(m.group(1), 16), m.group(2))); return
        if s == "SPU_RET(ctx);":
            if ret_label:
                items.append(("goto", pre, ret_label))
            else:
                items.append(("ret", pre))
            return
        if s.startswith("goto "):
            items.append(("code", f"{pre}{{ {s} }}\n" if pre else f"    {s}\n")); return
        items.append(("sync", f"    {pre}{{ {s} }}\n" if pre else f"    {s}\n"))

    def body_items(a, suffix, ret_label):
        nonlocal ninl
        for ln in fns[a]["body"]:
            if suffix:
                ln = re.sub(r"\b(loc_[0-9A-Fa-f]+)\b", r"\1" + suffix, ln)
            m = LABEL.match(ln)
            if m:
                items.append(("label", m.group(1))); continue
            c = CALL.match(ln)
            if c and int(c.group(1), 16) and c.group(2):
                callee = next((b for b in fns if fns[b]["name"] == c.group(2)), None)
                if callee is not None and is_leaf(fns[callee]):
                    ninl += 1
                    rl = f"_ret{ninl}"
                    items.append(("code", f"    _r0 = spu_link(0x{c.group(1)});\n"))
                    items.append(("raw", f"    {{ const int32_t _si{ninl} = (int32_t)ctx->image_id;\n"))
                    body_items(callee, f"_i{ninl}", rl)
                    items.append(("label", rl))
                    items.append(("raw", f"    ctx->pc = _r0._u32[0]; spu_img_restore(ctx, _si{ninl}); }}\n"))
                    continue
            st = ln.strip()
            m = re.fullmatch(r"if \((.*)\) \{ (.*) \}", st)
            if m and not other_ctx(m.group(1)):
                emit_stmt(m.group(2), f"if ({m.group(1)}) ", ret_label); continue
            m = re.fullmatch(r"\{ (.*) \}", st)
            if m and ("SPU_DIRECT" in m.group(1) or "SPU_RET" in m.group(1)):
                emit_stmt(m.group(1), "", ret_label); continue
            if st in ("SPU_RET(ctx);", "SPU_RET(ctx); return;"):
                emit_stmt("SPU_RET(ctx);", "", ret_label); continue
            if other_ctx(ln):
                impure.append(st[:80])
                items.append(("sync", ln)); continue
            items.append(("code", ln))

    for a in order:
        items.append(("label", f"F_{a:X}"))
        body_items(a, "", None)
        items.append(("end",))

    text = "".join(str(x) for it in items for x in it[1:])
    used = sorted({int(n) for n in GPR.findall(text)})
    wr = sorted({int(n) for n in WR.findall(text)} | {0})
    if 0 not in used:
        used = sorted(set(used) | {0})
    spill = " ".join(f"ctx->gpr[{n}] = {L(n)};" for n in wr)
    reload = " ".join(f"{L(n)} = ctx->gpr[{n}];" for n in used)
    name = fns[entry]["name"]
    out = [f"\n/* Native region (tools/spu_region.py): {len(members)} functions from 0x{entry:X}, "
           f"{ninl} leaf calls inlined. */\n",
           f"void {name}__region(spu_context* ctx) {{\n",
           "    uint8_t* const _ls = ctx->ls; (void)_ls;\n",
           "    " + " ".join(f"u128 {L(n)} = ctx->gpr[{n}];" for n in used) + "\n",
           "    void (*_xfn)(spu_context*) = 0; uint32_t _xpc = 0;\n"]
    for it in items:
        k = it[0]
        if k == "label":
            out.append(f"{it[1]}:;\n")
        elif k == "code":
            out.append(subst(it[1]))
        elif k == "raw":
            out.append(it[1])
        elif k == "end":   # a lifted body that falls off its end returns to the drain
            out.append("    goto _XE;\n")
        elif k == "goto":
            out.append(f"    {subst(it[1])}{{ goto {it[2]}; }}\n")
        elif k == "ret":
            out.append(f"    {subst(it[1])}{{ goto _XR; }}\n")
        elif k == "jump":
            pre, t, fn = it[1], it[2], it[3]
            if t in mem:
                out.append(f"    {subst(pre)}{{ if (__builtin_expect(spu_region_stay(ctx, 0x{t:X}u), 1)) goto F_{t:X}; "
                           f"_xpc = 0x{t:X}u; _xfn = {fn}; goto _XT; }}\n")
            else:
                out.append(f"    {subst(pre)}{{ _xpc = 0x{t:X}u; _xfn = {fn}; goto _XD; }}\n")
        elif k == "sync":
            out.append(f"    {spill}\n{it[1]}    {reload}\n")
    # Shared exits, one register write-back each:
    #   _XT  the lifted SPU_DIRECT would not have tail-called: hand the target to the drain
    #   _XD  a branch out of the region: SPU_DIRECT with the target in _xpc/_xfn
    #   _XR  SPU_RET;  _XE  the end of a lifted body (a return to the drain)
    out.append(f"_XT:;\n    {spill}\n    ctx->pc = _xpc; g_spu_trampoline_fn = _xfn; return;\n")
    out.append(f"_XD:;\n    {spill}\n    ctx->pc = _xpc;\n"
               "    if (spu_region_stay(ctx, _xpc)) __attribute__((musttail)) return _xfn(ctx);\n"
               "    g_spu_trampoline_fn = _xfn; return;\n")
    out.append(f"_XR:;\n    {spill}\n    SPU_RET(ctx);\n")
    out.append(f"_XE:;\n    {spill}\n    return;\n")
    out.append("}\n")
    return members, ninl, impure, out


PRE = """
/* Native SPU regions (tools/spu_region.py). */
#if defined(SPU_LS_NODIAG) && !defined(__ARM_NEON) && SPU_LS_FAST
#define RG_LD(a) spu_lsp_read128(_ls, (a))
#define RG_ST(a, v) spu_lsp_write128(_ls, (a), (v))
#else
#define RG_LD(a) spu_ls_read128(ctx, (a))
#define RG_ST(a, v) spu_ls_write128(ctx, (a), (v))
#endif
"""

# --fast-fp (experiment): plain x86 float ops in the region, without the SPU
# range/-0 handling. Not exact: verify mode counts the differences.
FASTFP = """
#if defined(__AVX__) && defined(__FMA__)
#include <immintrin.h>
#define RGF(x) _mm_castsi128_ps(spu__x8_ld(x))
/* + (+0) turns an RZ -0 into the +0 the SPU gives (one add, as the exact path does). */
#define RGS(v) spu__x8_st(_mm_castps_si128(spu__xq_pz(v)))
static inline u128 rg_fa(u128 a, u128 b) { return RGS(_mm_add_ps(RGF(a), RGF(b))); }
static inline u128 rg_fs(u128 a, u128 b) { return RGS(_mm_sub_ps(RGF(a), RGF(b))); }
static inline u128 rg_fm(u128 a, u128 b) { return RGS(_mm_mul_ps(RGF(a), RGF(b))); }
static inline u128 rg_fma(u128 a, u128 b, u128 c) { return RGS(_mm_fmadd_ps(RGF(a), RGF(b), RGF(c))); }
static inline u128 rg_fms(u128 a, u128 b, u128 c) { return RGS(_mm_fmsub_ps(RGF(a), RGF(b), RGF(c))); }
static inline u128 rg_fnms(u128 a, u128 b, u128 c) { return RGS(_mm_fnmadd_ps(RGF(a), RGF(b), RGF(c))); }
#define spu_fa rg_fa
#define spu_fs rg_fs
#define spu_fm rg_fm
#define spu_fma rg_fma
#define spu_fms rg_fms
#define spu_fnms rg_fnms
#endif
"""


def run(path, entries, maxfn=64, fastfp=False):
    bak = path + ".preregion"
    if not os.path.exists(bak):
        shutil.copyfile(path, bak)
    lines = open(bak, encoding="latin-1").readlines()
    fns, _ = parse(lines)
    tail, renames = [PRE + (FASTFP if fastfp else "")], {}
    for e in entries:
        if e not in fns:
            sys.exit(f"no function at 0x{e:X}")
        members, ninl, impure, out = build(fns, e, maxfn)
        tail += out
        renames[fns[e]["start"]] = fns[e]["name"]
        print(f"region 0x{e:X}: {len(members)} functions, {ninl} leaf calls inlined, "
              f"{len(impure)} sync lines{' (verify may repeat side effects)' if impure else ''}")
        for s in impure[:8]:
            print("   sync:", s)
    res = []
    for i, ln in enumerate(lines):
        if i in renames:
            n = renames[i]
            res.append(f"void {n}__region(spu_context* ctx);\n")
            res.append(f"void {n}__lifted(spu_context* ctx);\n")
            res.append(f"void {n}(spu_context* ctx) {{ SPU_REGION_ENTER(ctx, {n}__region, {n}__lifted); }}\n")
            res.append(f"void {n}__lifted(spu_context* ctx) {{\n")
        else:
            res.append(ln)
    res += tail
    open(path, "w", encoding="latin-1", newline="").writelines(res)


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    ff = "--fast-fp" in sys.argv
    args = [a for a in sys.argv[1:] if a != "--fast-fp"]
    run(args[0], [int(x, 16) for x in args[1:]], fastfp=ff)
