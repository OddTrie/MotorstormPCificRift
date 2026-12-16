"""Constant-target indirect branches become direct branches.

The lifter emits every computed `bi`/`bid`/`bie` as an unwind to the drain loop plus
a full runtime dispatch (spu_indirect_branch: ownership checks, dispatch cache,
lookup). In the WWS job runtime most of them branch to a constant the same block
just loaded (`ila $2, 0x5F98` ... `bid $2`, the interrupt-disable sequences around
DMA): 805 of 920 computed-branch sites in the lifted code (2026-12-10). On the Deck the
SPURS lanes spent ~17% of their time in dispatch.

When the target register's last write in the block is an il/ila constant and the file
defines a lifted function at that address, the dispatch is replaced with SPU_DIRECT,
exactly what the lifter emits for a `br` to another function: a tail call when the
drain loop has nothing to do on this step (no pending interrupt, not the first step,
no stack-reset hint), else the trampoline. The register write and the interrupt
enable bit are kept. Addresses the resolver treats specially are left alone.

    python spu_const_ib.py <spu dir>
"""
import os, re, sys

SPECIAL = {0x9C0, 0x9D0, 0xA00, 0xA70, 0x4A40, 0x3FF00}
DISPATCH = re.compile(r"^(\s*)((?:ctx->int_enable = [01]; )?)ctx->pc = ctx->gpr\[(\d+)\]\._u32\[0\]; "
                      r"g_spu_trampoline_fn = spu_indirect_branch; return;\s*$")
FUNC = re.compile(r"^(?:SPU_FN )?void ([A-Za-z0-9_]+?)spu_func_([0-9A-F]{8})\(spu_context\* ctx\) \{\s*$")
CONST = r"^\s*ctx->gpr\[{r}\] = spu_il[a]?\((0x[0-9A-Fa-f]+|-?\d+)\);\s*$"
WRITE = r"ctx->gpr\[{r}\](?:\._[a-z0-9]+\[\d+\])? ="

def convert(text):
    lines = text.split("\n")
    defined = set()
    for l in lines:
        m = FUNC.match(l)
        if m:
            defined.add((m.group(1), int(m.group(2), 16)))
    prefix_of = {}
    n = 0
    cur = None
    for i, l in enumerate(lines):
        m = FUNC.match(l)
        if m:
            cur = m.group(1)
            continue
        d = DISPATCH.match(l)
        if not d or cur is None:
            continue
        ind, ied, r = d.group(1), d.group(2), d.group(3)
        tgt = None
        for j in range(i - 1, max(i - 64, -1), -1):
            p = lines[j]
            if FUNC.match(p) or p.startswith("loc_") or "SPU_DIRECT" in p or "return;" in p or "goto " in p:
                break
            c = re.match(CONST.format(r=r), p)
            if c:
                v = int(c.group(1), 0) & 0x3FFFC
                tgt = v
                break
            if re.search(WRITE.format(r=r), p):
                break
        if tgt is None or tgt in SPECIAL or (cur, tgt) not in defined:
            continue
        eol = "\r" if l.endswith("\r") else ""
        # Inside an interrupt handler (irq_saved) the resolver restores the
        # interrupted registers at srr0 with interrupts enabled: keep the dispatch there.
        lines[i] = (f"{ind}{ied}if (__builtin_expect(!ctx->irq_saved || !ctx->int_enable || "
                    f"(ctx->irq_resume_pc & SPU_LS_MASK) != 0x{tgt:X}u, 1)) "
                    f"SPU_DIRECT(ctx, 0x{tgt:X}, {cur}spu_func_{tgt:08X}); "
                    f"ctx->pc = ctx->gpr[{r}]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;{eol}")
        n += 1
    return "\n".join(lines), n

def main(spu):
    total = 0
    for d, _, files in os.walk(spu):
        for f in files:
            if f != "spu_recomp.c":
                continue
            p = os.path.join(d, f)
            with open(p, "rb") as h:
                old = h.read().decode("utf-8", "surrogateescape")
            new, n = convert(old)
            if n:
                with open(p, "wb") as h:
                    h.write(new.encode("utf-8", "surrogateescape"))
                total += n
    print(f"constant indirect branches made direct: {total}")

if __name__ == "__main__":
    main(sys.argv[1])
