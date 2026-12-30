"""Hook the host FMOD DSP loops (ps3recomp/runtime/spu/spu_snd_native.h) into the lifted sound code.

usage: integrate-snd-native.py <spu dir>

Each hooked loop gets a call to its host version at the loop head. The lifted block must be
exactly the one the host loop was written from (hash below), else that file is left alone.
Running it twice changes nothing.
"""
import hashlib, os, sys

INC = '#include "../../runtime/spu/spu_helpers.h"\n'


def hook(spu, mod, name, label, trampoline_fn, tail, sha, call, after=""):
    f = os.path.join(spu, mod, "spu_recomp.c")
    t = open(f, "rb").read().decode().replace("\r\n", "\n")
    if name + "(ctx)" in t:
        print(f"snd native: {mod} already integrated"); return
    head = f"loc_{label:08X}:\n"
    check = ("        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { "
             f"ctx->pc = 0x{label:X}; g_spu_trampoline_fn = {trampoline_fn}; return; }}\n")
    a = t.find(head + check); b = t.find(tail, a)
    if a < 0 or b < 0 or t.count(head + check) != 1:
        print(f"snd native: {mod} loop not found, left as lifted"); return
    e = b + len(tail)
    if hashlib.sha256(t[a:e].encode()).hexdigest() != sha:
        print(f"snd native: {mod} loop differs from the expected lift, left as lifted"); return
    s = a + len(head) + len(check)
    t = t[:s] + "#ifdef SPU_SND_NATIVE_OK\n" + call + "#endif\n" + t[s:e] + after + t[e:]
    if '"../../runtime/spu/spu_snd_native.h"' not in t:
        assert t.count(INC) == 1
        t = t.replace(INC, INC + '#include "../../runtime/spu/spu_snd_native.h"\n')
    open(f, "wb").write(t.encode())
    print(f"snd native: {mod} {label:X} hooked")


spu = sys.argv[1]

# fmod_dsp_A: biquad inner loop at 0x38998, the copy inside fmod_dsp_A_spu_func_000387F0
# (the resume entry 0x38998 has its own copy, left lifted).
hook(spu, "fmod_dsp_A", "snd_fmodA_38998", 0x38998, "fmod_dsp_A_spu_func_00038998",
     "        if (ctx->gpr[68]._u32[0] != 0) goto loc_00038998;\n",
     "9228da15a42499a004b97d3532462f26353b9248d60216798ddedf609342d8f9",
     "        { const int sn_ = snd_fmodA_38998(ctx);   /* host loop, spu_snd_native.h */\n"
     "          if (sn_ == 0) goto loc_00038A48;\n"
     "          if (sn_ == 1) { ctx->pc = 0x38998; g_spu_trampoline_fn = fmod_dsp_A_spu_func_00038998; return; } }\n")

# fmod_dsp_B: biquad loop at 0x36A40 (its check at 0x36ACC) inside fmod_dsp_B_spu_func_00036920.
hook(spu, "fmod_dsp_B", "snd_fmodB_36A40", 0x36A40, "fmod_dsp_B_spu_func_00036A40",
     "        if (ctx->gpr[10]._u32[0] != 0) goto loc_00036A40;\n",
     "c567baa69dcd97b31f4b6adbe6e37e7a49dd44183f993bf8310e4bd454668ac8",
     "        { const int sn_ = snd_fmodB_36A40(ctx);   /* host loop, spu_snd_native.h */\n"
     "          if (sn_ == 0) goto snd_fmodB_36A40_done;\n"
     "          if (sn_ == 1) { ctx->pc = 0x36A40; g_spu_trampoline_fn = fmod_dsp_B_spu_func_00036A40; return; }\n"
     "          if (sn_ == 3) { ctx->pc = 0x36ACC; g_spu_trampoline_fn = fmod_dsp_B_spu_func_00036ACC; return; } }\n",
     "#ifdef SPU_SND_NATIVE_OK\nsnd_fmodB_36A40_done:;\n#endif\n")


# fmod_dsp_E: the mixer's block loops (spu_mix.h), at every copy of the loop head.
def mix(spu):
    f = os.path.join(spu, "fmod_dsp_E", "spu_recomp.c")
    t = open(f, "rb").read().decode().replace("\r\n", "\n")
    if "spu_mix.h" in t:
        print("snd native: fmod_dsp_E already integrated"); return
    for label, call in ((0x37290, "SPU_MIX_COPY"), (0x376B8, "SPU_MIX_ADD")):
        head = (f"loc_{label:08X}:\n        if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) {{ "
                f"ctx->pc = 0x{label:X}; g_spu_trampoline_fn = fmod_dsp_E_spu_func_{label:08X}; return; }}\n")
        n = t.count(head)
        if not n:
            sys.exit(f"snd native: fmod_dsp_E {label:X} not found")
        t = t.replace(head, head + f"        {call}(ctx);\n")
        print(f"snd native: fmod_dsp_E {label:X} hooked ({n})")
    assert t.count(INC) == 1
    t = t.replace(INC, INC + '#include "../../runtime/spu/spu_mix.h"\n')
    open(f, "wb").write(t.encode())


mix(spu)


# The effects as a whole (spu_nj_snd.h): first thing in each one's main function.
def fx(spu):
    for mod, addr, kind in (("A", 0x38AD0, "SN_EQ"), ("B", 0x36B40, "SN_REVERB"), ("C", 0x35F70, "SN_RETURN"),
                            ("D", 0x36E70, "SN_LEVEL"), ("E", 0x37170, "SN_SEND")):
        f = os.path.join(spu, "fmod_dsp_" + mod, "spu_recomp.c")
        t = open(f, "rb").read().decode().replace("\r\n", "\n")
        if "SPU_SND_FX(" in t:
            print(f"snd native: fmod_dsp_{mod} main already hooked"); continue
        name = f"fmod_dsp_{mod}_spu_func_{addr:08X}"
        head = f"\nvoid {name}(spu_context* ctx) {{\n"        # spu_fn_abi.py adds SPU_FN later
        if t.count(head) != 1 or t.count(INC) != 1:
            sys.exit(f"snd native: {name} not found")
        t = t.replace(head, head + f"        SPU_SND_FX(ctx, {kind}, {name});\n")
        t = t.replace(INC, INC + '#include "../../runtime/spu/spu_nj_snd.h"\n')
        open(f, "wb").write(t.encode())
        print(f"snd native: {name} hooked")


fx(spu)

# What the mixer asks each effect first (a description: function to call before, main function).
def what(spu):
    for mod, addr, before, main in (("A", 0x38790, 0, 0x38AD0), ("B", 0x35F18, 0x35F10, 0x36B40), ("C", 0x35F10, 0, 0x35F70),
                                    ("D", 0x36390, 0, 0x36E70), ("E", 0x37110, 0, 0x37170)):
        f = os.path.join(spu, "fmod_dsp_" + mod, "spu_recomp.c")
        t = open(f, "rb").read().decode().replace("\r\n", "\n")
        if "SPU_SND_WHAT(" in t:
            continue
        name = f"fmod_dsp_{mod}_spu_func_{addr:08X}"
        head = f"\nvoid {name}(spu_context* ctx) {{\n"
        if t.count(head) != 1:
            sys.exit(f"snd native: {name} not found")
        open(f, "wb").write(t.replace(head, head + f"        SPU_SND_WHAT(ctx, 0x{before:X}, 0x{main:X});\n").encode())


what(spu)
