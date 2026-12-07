#!/usr/bin/env python3
"""List or extract files from a MotorStorm .psarc, for making mods.

  python tools/psarc_extract.py ms2.psarc --list [filter]
  python tools/psarc_extract.py ms2.psarc --out mods/mymod/files [filter ...]

Extracted paths match what mods/<name>/files/ expects, so editing the copy and
leaving it in place replaces the original at boot.
"""
import argparse, os, struct, sys, zlib


def read_psarc(path):
    f = open(path, "rb")
    hdr = f.read(32)
    if hdr[:4] != b"PSAR":
        sys.exit(f"{path}: not a PSARC")
    comp = hdr[8:12]
    toclen, esz, n, bs = struct.unpack(">IIII", hdr[12:28])
    toc = f.read(toclen - 32)
    entries = []
    for i in range(n):
        e = toc[i * esz:(i + 1) * esz]
        blk = struct.unpack(">I", e[16:20])[0]
        size = int.from_bytes(e[20:25], "big")
        off = int.from_bytes(e[25:30], "big")
        entries.append((blk, size, off))
    nb = 2 if bs <= 0x10000 else 3 if bs <= 0x1000000 else 4
    tbl = toc[n * esz:]
    blocks = [int.from_bytes(tbl[i:i + nb], "big") for i in range(0, len(tbl) - nb + 1, nb)]

    def data(idx):
        blk, size, off = entries[idx]
        out = bytearray()
        f.seek(off)
        while len(out) < size:
            z = blocks[blk]; blk += 1
            raw = f.read(z if z else bs)
            want = min(bs, size - len(out))
            if z and len(raw) != want and comp == b"zlib":
                try:
                    raw = zlib.decompress(raw)
                except zlib.error:
                    pass   # stored block that happens to be shorter than bs
            out += raw[:want]
        return bytes(out)

    names = data(0).decode("utf-8", "replace").split("\n")
    return [n_.lstrip("/") for n_ in names if n_], data


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("psarc")
    ap.add_argument("filters", nargs="*", help="substrings; a file matching any is listed/extracted")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--out")
    a = ap.parse_args()
    names, data = read_psarc(a.psarc)
    pick = [(i + 1, nm) for i, nm in enumerate(names)
            if not a.filters or any(s.lower() in nm.lower() for s in a.filters)]
    if a.list or not a.out:
        for _, nm in pick:
            print(nm)
        print(f"{len(pick)} of {len(names)} files", file=sys.stderr)
        return
    for idx, nm in pick:
        dst = os.path.join(a.out, *nm.split("/"))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as o:
            o.write(data(idx))
        print(nm)
    print(f"extracted {len(pick)} file(s) to {a.out}", file=sys.stderr)


if __name__ == "__main__":
    main()
