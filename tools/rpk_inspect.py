"""rpk_inspect.py - read MotorStorm Pacific Rift .rpk (EVOS "Resource PacK") files.

Usage:
  python tools/rpk_inspect.py <file.rpk>                 summary by resource type
  python tools/rpk_inspect.py <file.rpk> --list [text]   one line per resource (filter on name)
  python tools/rpk_inspect.py <file.rpk> --out <dir> [text]   write each resource blob to <dir>
  python tools/rpk_inspect.py <file.rpk> --dds <dir> [text|id] export textures as .dds

Format (all big-endian, packed, no alignment):

  0x00  "EVOSBIG "                     magic
  0x08  u32 len, char[len]             "Resource PacK file"
        u32 meta_size                  bytes from meta_start to the first blob
        u32 meta_start                 0x26
  meta_start:
        "EVOSBIG "
        u64 rpk_id                     (type tag 0x0001)
        u32 0x00040000                 version?
        u32 0x11111111                 table start marker
        u32 n_resources
        u32 n_names                    total name refs across all entries
        u32 n_deps                     total dependency ids across all entries
        u32 names_size                 bytes of string table 1 (names)
        u32 sources_size               bytes of string table 2 (source files / tools)
        u64 root_id                    the package resource (its entry is in the table)
        char names[names_size]         NUL-terminated strings
        char sources[sources_size]
        entry[n_resources]:
            u64 id                     top 16 bits = resource type
            u32 size                   blob size
            u32 offset                 blob offset from file start
            u16 n_deps, u64 deps[n_deps]
            u16 n_names,   u32 name_off[n_names]      (into names; usually 1)
            u16 n_sources, u32 source_off[n_sources]  (into sources)
        u32 0x99999999                 table end marker
  blobs: each starts with "EVOSBIG " + its own u64 id, then type-specific data.

Texture blob (type 5), 43-byte header:
  +16 u16 version=2, +28 u16 w, +30 u16 h, +32 u16 depth, +34 u16 fmt, +36 u8 mips,
  +37 u8 kind (0 2D, 1 volume, 2 cube), +38 u8 flag (1 = Morton swizzle for uncompressed),
  +39 u32 data_size; data in DDS order. fmt: 01 A8R8G8B8, 02 RGBA16F, 09/0A/0B DXT1/3/5, 0C L8.
  See analysis/rpk/RPK_FORMAT.md.
"""
import os
import struct
import sys
from collections import Counter, defaultdict

MAGIC = b"EVOSBIG "

# Type tags seen so far (top 16 bits of a resource id). Names are guesses
# from the resource names; extend as more are confirmed.
TYPE_NAMES = {
    # "?" = guessed from blob contents, not confirmed against game code.
    0x0001: "rpk",
    0x0002: "vertex-format?",   # tiny: element count + (type, count, offset) bytes
    0x0003: "vertex-buffer?",   # packed half/float vertex data
    0x0004: "index-buffer?",    # u16 indices, 0xFFFF strip restarts
    0x0005: "texture",          # .dds source, GTF-style data
    0x0006: "effect",           # "file#technique#ps3" from .fx
    0x0007: "material",         # named shader params (shininess, ...)
    0x0008: "mesh",             # Maya shape; deps = vertex-buffer, index-buffer, material
    0x0009: "package",
    0x000A: "havok",            # Havok-5.5.0 packfile (.hkx physics)
    0x000B: "transform?",       # starts with 4x4 float matrices
    0x000C: "object-def?",      # object name
    0x000D: "world-package",
    0x0011: "font",
    0x0014: "object-inst?",
    0x001D: "gpu-program",      # "GPU Program" (compiled RSX shader)
}


class Reader:
    def __init__(self, data, pos=0):
        self.d, self.p = data, pos

    def take(self, n):
        if self.p + n > len(self.d):
            raise ValueError(f"read past end at 0x{self.p:X}")
        b = self.d[self.p:self.p + n]
        self.p += n
        return b

    def u16(self): return struct.unpack(">H", self.take(2))[0]
    def u32(self): return struct.unpack(">I", self.take(4))[0]
    def u64(self): return struct.unpack(">Q", self.take(8))[0]


def cstr(table, off):
    end = table.find(b"\0", off)
    return table[off:end if end >= 0 else len(table)].decode("latin-1")


def type_name(t):
    return TYPE_NAMES.get(t, f"type_{t:04x}")


def parse(data):
    r = Reader(data)
    if r.take(8) != MAGIC:
        raise ValueError("not an EVOSBIG file")
    title = r.take(r.u32())
    if title != b"Resource PacK file":
        raise ValueError(f"unexpected title {title!r}")
    meta_size, meta_start = r.u32(), r.u32()
    r.p = meta_start
    if r.take(8) != MAGIC:
        raise ValueError("no inner EVOSBIG header")
    h = {"meta_size": meta_size, "meta_start": meta_start, "rpk_id": r.u64(),
         "version": r.u32(), "marker": r.u32()}
    if h["marker"] != 0x11111111:
        raise ValueError(f"table marker 0x{h['marker']:08X} at 0x{r.p - 4:X}")
    (h["n_res"], h["n_names"], h["n_deps"],
     names_size, sources_size) = (r.u32() for _ in range(5))
    h["root_id"] = r.u64()
    names, sources = r.take(names_size), r.take(sources_size)

    entries = []
    for _ in range(h["n_res"]):
        e = {"id": r.u64(), "pos": r.p}          # pos = file offset of the u32 size field
        e["size"], e["offset"] = r.u32(), r.u32()
        e["type"] = e["id"] >> 48
        e["deps"] = [r.u64() for _ in range(r.u16())]
        e["names"] = [cstr(names, r.u32()) for _ in range(r.u16())]
        e["sources"] = [cstr(sources, r.u32()) for _ in range(r.u16())]
        e["name"] = e["names"][0] if e["names"] else None
        e["source"] = e["sources"][0] if e["sources"] else None
        entries.append(e)
    end = r.u32()
    if end != 0x99999999:
        raise ValueError(f"end marker 0x{end:08X} at 0x{r.p - 4:X}")
    h["table_end"] = r.p
    return h, entries


# ---- textures (type 0x0005) ----------------------------------------------
# blob: "EVOSBIG " u64 id, then
#   u16 version (2), 10 zero bytes, u16 width, u16 height, u16 depth,
#   u16 format, u8 mips, u8 kind (0 2D, 1 volume, 2 cube), u8 flag (1 almost
#   always; 0 seen on some 8-bit maps), u32 data_size, then data_size bytes:
#   per face, mips largest first (same order as DDS).
TEX_HDR = 43
# format -> (label, DDS fourcc or None, bytes per 4x4 block or None, bytes per pixel)
TEX_FMT = {
    0x01: ("A8R8G8B8", None, None, 4),
    0x02: ("RGBA16F", None, None, 8),
    0x09: ("DXT1", b"DXT1", 8, None),
    0x0A: ("DXT3", b"DXT3", 16, None),
    0x0B: ("DXT5", b"DXT5", 16, None),
    0x0C: ("L8", None, None, 1),
}


def tex_header(blob):
    w, h, depth, fmt = struct.unpack(">4H", blob[28:36])
    mips, kind, flag = blob[36], blob[37], blob[38]
    size = struct.unpack(">I", blob[39:43])[0]
    return {"w": w, "h": h, "depth": depth, "fmt": fmt, "mips": mips,
            "kind": kind, "flag": flag, "data_size": size}


def tex_to_dds(blob):
    """Return DDS bytes for a texture blob, or raise ValueError if unsupported."""
    t = tex_header(blob)
    if t["data_size"] != len(blob) - TEX_HDR:
        raise ValueError("data_size mismatch")
    f = TEX_FMT.get(t["fmt"])
    if not f or t["fmt"] == 0x02 or t["kind"] == 1:
        raise ValueError(f"unsupported format 0x{t['fmt']:02x} kind {t['kind']}")
    label, fourcc, bpb, bpp = f
    w, h = t["w"], t["h"]
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000            # caps|height|width|pixelformat|mipmapcount
    if bpb:
        flags |= 0x80000                                  # linearsize
        pitch = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bpb
        pf = struct.pack("<II4sIIIII", 32, 0x4, fourcc, 0, 0, 0, 0, 0)
    elif bpp == 4:
        flags |= 0x8
        pitch = w * 4
        # PS3 stores bytes A,R,G,B; read as a little-endian u32 the masks are:
        pf = struct.pack("<II4sIIIII", 32, 0x41, b"\0" * 4, 32,
                         0x0000FF00, 0x00FF0000, 0xFF000000, 0x000000FF)
    else:  # L8
        flags |= 0x8
        pitch = w
        pf = struct.pack("<II4sIIIII", 32, 0x20000, b"\0" * 4, 8, 0xFF, 0, 0, 0)
    data = blob[TEX_HDR:]
    if not bpb and t["flag"] == 1:                        # uncompressed + flag 1 = PS3 Morton swizzle
        data = unswizzle_all(data, w, h, bpp, t["mips"], 6 if t["kind"] == 2 else 1)
    elif pitched(t, bpp):                                 # linear: mips keep the top mip's row pitch
        data = repitch(data, w, h, bpp, t["mips"], 6 if t["kind"] == 2 else 1, False)
    caps1 = 0x1000 | (0x400008 if t["mips"] > 1 else 0)
    caps2 = 0xFE00 if t["kind"] == 2 else 0              # cubemap, all 6 faces
    if caps2:
        caps1 |= 0x8
    hdr = struct.pack("<4sIIIIIII44s", b"DDS ", 124, flags, h, w, pitch, 0,
                      t["mips"], b"\0" * 44) + pf + struct.pack("<IIIII", caps1, caps2, 0, 0, 0)
    return hdr + data


def _mip_dims(w, h, mips):
    for _ in range(mips):
        yield w, h
        w, h = max(1, w >> 1), max(1, h >> 1)


def pitched(t, bpp):
    """True if a linear (flag 0) uncompressed texture stores every mip row with the top mip's pitch."""
    if not bpp or t["flag"] != 0:
        return False
    faces = 6 if t["kind"] == 2 else 1
    tight = faces * sum(mw * mh * bpp for mw, mh in _mip_dims(t["w"], t["h"], t["mips"]))
    padded = faces * sum(t["w"] * bpp * mh for mw, mh in _mip_dims(t["w"], t["h"], t["mips"]))
    return padded != tight and t["data_size"] == padded


def repitch(data, w, h, bpp, mips, faces, to_pitched):
    """Convert between tight DDS mip rows and rows padded to the top mip's pitch."""
    pitch = w * bpp
    out, pos = bytearray(), 0
    for _ in range(faces):
        for mw, mh in _mip_dims(w, h, mips):
            row = mw * bpp
            for _ in range(mh):
                if to_pitched:
                    out += data[pos:pos + row] + b"\xee" * (pitch - row)   # PS3 tools fill with 0xEE
                    pos += row
                else:
                    out += data[pos:pos + row]
                    pos += pitch
    return bytes(out)


def _swz_index(x, y, w, h):
    """PS3 swizzle: interleave x/y bits (x first) while both dims have bits, then the larger dim's rest."""
    z, bit, sx, sy = 0, 0, w >> 1, h >> 1
    i = 0
    while sx or sy:
        if sx:
            z |= ((x >> i) & 1) << bit; bit += 1; sx >>= 1
        if sy:
            z |= ((y >> i) & 1) << bit; bit += 1; sy >>= 1
        i += 1
    return z


def unswizzle(data, w, h, bpp):
    out = bytearray(len(data))
    for y in range(h):
        for x in range(w):
            s = _swz_index(x, y, w, h) * bpp
            o = (y * w + x) * bpp
            out[o:o + bpp] = data[s:s + bpp]
    return bytes(out)


def unswizzle_all(data, w, h, bpp, mips, faces):
    """Unswizzle every mip of every face (DDS order: face-major, mips largest first)."""
    out, pos = bytearray(), 0
    for _ in range(faces):
        mw, mh = w, h
        for _ in range(mips):
            n = mw * mh * bpp
            out += unswizzle(data[pos:pos + n], mw, mh, bpp)
            pos += n
            mw, mh = max(1, mw >> 1), max(1, mh >> 1)
    return bytes(out) + data[pos:]


def check(data, h, entries):
    """Return a list of problems (empty if the file parsed cleanly)."""
    bad = []
    if h["meta_start"] + h["meta_size"] != min((e["offset"] for e in entries), default=len(data)):
        bad.append("meta_size does not point at the first blob")
    ids = {e["id"] for e in entries}
    for e in entries:
        o = e["offset"]
        if o + e["size"] > len(data):
            bad.append(f"{e['id']:016x} runs past end of file")
        elif data[o:o + 8] != MAGIC or struct.unpack(">Q", data[o + 8:o + 16])[0] != e["id"]:
            bad.append(f"{e['id']:016x} blob header mismatch at 0x{o:X}")
        for d in e["deps"]:
            if d not in ids:
                bad.append(f"{e['id']:016x} depends on missing {d:016x}")
                break
    if sum(len(e["deps"]) for e in entries) != h["n_deps"]:
        bad.append("n_deps does not match entries")
    if sum(len(e["names"]) for e in entries) != h["n_names"]:
        bad.append("n_names does not match entries")
    if h["root_id"] not in ids:
        bad.append("root id not in table")
    return bad


def main(argv):
    if not argv:
        print(__doc__)
        return 1
    path, args = argv[0], argv[1:]
    with open(path, "rb") as f:
        data = f.read()
    h, entries = parse(data)
    problems = check(data, h, entries)

    flt = None
    if args and args[0] in ("--list", "--out", "--dds"):
        rest = args[2:] if args[0] in ("--out", "--dds") else args[1:]
        flt = rest[0].lower() if rest else None
    sel = [e for e in entries if not flt or flt in (e["name"] or "").lower() or flt == f"{e['id']:016x}"]

    if args and args[0] == "--list":
        for e in sel:
            print(f"{e['id']:016x} {type_name(e['type']):<14} {e['size']:>10} @0x{e['offset']:08X} "
                  f"deps={len(e['deps']):<3} {' | '.join(e['names']) or '-'}  <- {' | '.join(e['sources']) or '-'}")
    elif args and args[0] == "--out":
        out = args[1]
        os.makedirs(out, exist_ok=True)
        for e in sel:
            base = (e["name"] or f"{e['id']:016x}").replace("\\", "/").split("/")[-1]
            base = "".join(c if c.isalnum() or c in "._-#" else "_" for c in base)
            fn = os.path.join(out, f"{e['id']:016x}_{base}.{type_name(e['type']).rstrip('?')}")
            with open(fn, "wb") as f:
                f.write(data[e["offset"]:e["offset"] + e["size"]])
        print(f"wrote {len(sel)} blobs to {out}")
    elif args and args[0] == "--dds":
        out = args[1]
        os.makedirs(out, exist_ok=True)
        n, skipped = 0, Counter()
        for e in sel:
            if e["type"] != 5:
                continue
            blob = data[e["offset"]:e["offset"] + e["size"]]
            try:
                dds = tex_to_dds(blob)
            except ValueError as ex:
                skipped[str(ex)] += 1
                continue
            base = (e["name"] or f"{e['id']:016x}").replace("\\", "/").split("/")[-1]
            base = base.rsplit(".", 1)[0]
            with open(os.path.join(out, f"{e['id']:016x}_{base}.dds"), "wb") as f:
                f.write(dds)
            n += 1
        print(f"wrote {n} .dds to {out}" + (f"; skipped {dict(skipped)}" if skipped else ""))
    else:
        print(f"{path}: {len(data)} bytes, {h['n_res']} resources, {h['n_deps']} deps, "
              f"rpk {h['rpk_id']:016x}, root {h['root_id']:016x}, names {h['n_names']}")
        by = defaultdict(lambda: [0, 0])
        for e in entries:
            by[e["type"]][0] += 1
            by[e["type"]][1] += e["size"]
        for t, (n, sz) in sorted(by.items(), key=lambda kv: -kv[1][1]):
            ex = next(e["name"] for e in entries if e["type"] == t)
            print(f"  {t:04x} {type_name(t):<14} {n:>6} x  {sz:>11} bytes   e.g. {ex}")
        srcs = Counter((e["source"] or "").rsplit(".", 1)[-1].lower() for e in entries)
        print("  source extensions:", ", ".join(f"{k or '-'}:{v}" for k, v in srcs.most_common(12)))
    print("OK" if not problems else "PROBLEMS:\n  " + "\n  ".join(problems[:20]))
    return 0 if not problems else 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
