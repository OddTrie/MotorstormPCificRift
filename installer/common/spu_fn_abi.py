"""Tag the lifted SPU functions with SPU_FN (runtime/spu/spu_context.h).

SPU_FN is the SysV calling convention on Win64 clang builds and empty elsewhere.
Under the default Win64 ABI every lifted function that uses more than six vector
registers saved and restored up to ten of them (xmm6-15) on each call: ~5% of the
code of a hot job module. With SysV they are caller-saved, and lifted code keeps its
state in ctx, so little is live across calls: -6% instructions, -7% code. On the
Steam Deck (the Windows exe under Proton) it measured +5% race fps (2026-12-10,
3 interleaved rounds, 22.7 -> 23.9).

Every lifted function, everything they tail-call (spu_indirect_branch and _mt), and
every function pointer type that holds one must agree. The runtime side is in the
runtime sources; this pass is the generated side, run last by regen_spu.py so the
lifter output (and its line numbers, which spu_patches.json uses) is unchanged
before it. The compiler rejects any mismatch, so a missed site fails the build
rather than miscompiling.

    python spu_fn_abi.py <spu dir>
"""
import os, re, sys

RULES = [
    # lifted function definitions and prototypes
    (re.compile(r"^void ([A-Za-z0-9_]+_spu_func_[0-9A-F]+)\(spu_context\* ctx\)", re.M),
     r"SPU_FN void \1(spu_context* ctx)"),
    # the indirect-branch resolvers that lifted code tail-calls (generated header copies)
    (re.compile(r"^void (spu_indirect_branch(?:_mt)?)\(spu_context\* ctx\);", re.M),
     r"SPU_FN void \1(spu_context* ctx);"),
    # entry points declared from another file
    (re.compile(r"^extern void ([A-Za-z0-9_]+_spu_func_[0-9A-F]+)\(spu_context\*\);", re.M),
     r"extern SPU_FN void \1(spu_context*);"),
    # the native-loop function (gen-native-loop.py)
    (re.compile(r"^SPU_NL_LINKAGE void SPU_NL_NAME\(", re.M),
     r"SPU_NL_LINKAGE SPU_FN void SPU_NL_NAME("),
]

def tag(text):
    for pat, rep in RULES:
        text = pat.sub(rep, text)
    return text

def main(spu):
    n = 0
    for d, _, files in os.walk(spu):
        for f in files:
            if not f.endswith((".c", ".h")):
                continue
            p = os.path.join(d, f)
            with open(p, "rb") as h:
                raw = h.read()
            old = raw.decode("utf-8", "surrogateescape")
            new = tag(old)
            if new != old:
                with open(p, "wb") as h:
                    h.write(new.encode("utf-8", "surrogateescape"))
                n += 1
    print(f"SPU_FN: {n} file(s) tagged")

if __name__ == "__main__":
    main(sys.argv[1])
