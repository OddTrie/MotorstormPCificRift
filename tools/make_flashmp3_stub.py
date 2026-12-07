"""Write a self-made stand-in for /dev_flash/sys/external/flashMP3.pic.

No Sony code or data: a minimal big-endian ELF with one ALLOC section holding a
few hand-assembled SPU instructions. The game's PPU parser (func_0071DBA8) only
needs e_ident "ELF", e_machine 0x17 (SPU), e_entry and the section table; the
SPU loader (spu_func_000076C0) DMAs the section to LS 0x19800 and calls e_entry
with 11 register args (r3..r13; r4 = out struct, r5 = second out struct).

Stub body ("skip"): zero both out structs, return r3 = 0, i.e. "no bytes
consumed, no samples produced", then bi r0. The runtime's MP3 HLE hook
(MS_MP3_HLE=decode) recognises the MARKER after the code and replaces the call
with a host decode; without the hook the stub runs as-is in the SPU interpreter.

    python -I tools/make_flashmp3_stub.py [out_path] [--ret N]
"""
import struct, sys, os

MARKER = b"MP3HLE01"

def il(rt, imm):        return (0x081 << 23) | ((imm & 0xFFFF) << 7) | rt
def stqd(rt, ra, off):  return (0x24 << 24) | (((off >> 4) & 0x3FF) << 14) | (ra << 7) | rt
def bi(ra):             return (0x1A8 << 21) | (ra << 7)
NOP = 0x40200000

def body(ret):
    code = [il(6, 0), stqd(6, 4, 0), stqd(6, 5, 0), il(3, ret), bi(0), NOP, NOP, NOP]
    b = b"".join(struct.pack(">I", w) for w in code)      # 0x20 bytes
    b += MARKER + b"\0" * 8                               # marker at +0x20
    return b + b"\0" * (-len(b) % 128)

def elf(text):
    EH, SH = 0x34, 40
    text_off = 0x80
    shstr = b"\0.text\0.shstrtab\0"
    shstr_off = text_off + len(text)
    shoff = (shstr_off + len(shstr) + 15) & ~15
    ident = b"\x7fELF" + bytes([1, 2, 1]) + b"\0" * 9    # 32-bit, big-endian
    hdr = ident + struct.pack(">HHIIIIIHHHHHH",
        2, 0x17, 1, 0, 0, shoff, 0, EH, 0, 0, SH, 3, 2)
    def sh(name, typ, flags, addr, off, size, align):
        return struct.pack(">IIIIIIIIII", name, typ, flags, addr, off, size, 0, 0, align, 0)
    shdrs = (sh(0, 0, 0, 0, 0, 0, 0)
             + sh(1, 1, 6, 0, text_off, len(text), 128)   # .text PROGBITS ALLOC|EXEC
             + sh(7, 3, 0, 0, shstr_off, len(shstr), 1))  # .shstrtab
    out = bytearray(shoff + len(shdrs))
    out[0:len(hdr)] = hdr
    out[text_off:text_off + len(text)] = text
    out[shstr_off:shstr_off + len(shstr)] = shstr
    out[shoff:] = shdrs
    return bytes(out)

if __name__ == "__main__":
    args = sys.argv[1:]
    ret = 0
    if "--ret" in args:
        i = args.index("--ret"); ret = int(args[i + 1], 0); del args[i:i + 2]
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    path = args[0] if args else os.path.join(root, "fw_hle", "dev_flash", "sys", "external", "flashMP3.pic")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, "wb").write(elf(body(ret)))
    print(f"wrote {path} ({os.path.getsize(path)} bytes, ret={ret})")
