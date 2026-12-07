"""rpk_pack.py - replace textures inside a MotorStorm Pacific Rift .rpk.

Usage:
  python tools/rpk_pack.py <in.rpk> <out.rpk> <tex.dds | dir> ...
  python tools/rpk_pack.py <in.rpk> <out.rpk> --add <name.dds> ...

--add puts each file in as a new texture resource named after the file (a fresh id, made like
the pack's first texture, listed under the root package). The name must not exist yet.

Each .dds is matched to a texture resource by file name:
  <16 hex id>_anything.dds   -> that resource id (what `rpk_inspect.py --dds` writes)
  name.dds                   -> the texture whose resource name ends in name.dds (must be unique)
A directory adds every .dds inside it. Workflow:
  python tools/rpk_inspect.py track_rift.rpk --dds tex rusty      # export
  (edit tex/*.dds in any DDS-capable editor; keep the file names)
  python tools/rpk_pack.py track_rift.rpk out/track_rift.rpk tex  # repack
then drop out/track_rift.rpk into mods/<mod>/files/<same path as on the disc>.

Supported DDS input: DXT1/DXT3/DXT5 (fourcc), 32-bit RGB(A) with any channel masks,
8-bit luminance. Non-DX10 headers only. Width, height, mip count and format may
differ from the original; the texture kind (2D/cube) and swizzle flag are kept.
Uncompressed data is re-swizzled when the original texture was swizzled (flag 1),
or re-padded to the top mip's row pitch when the original linear texture was.

Repacking: the metadata/table block is copied unchanged except for each entry's
u32 size/offset, and blobs are written back in their original file order,
packed back to back (as the original files are). See analysis/rpk/RPK_FORMAT.md.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpk_inspect as R  # noqa: E402


# ---- DDS -> texture blob -------------------------------------------------

def _mask_shift(m):
    if not m:
        return None
    s = 0
    while not (m >> s) & 1:
        s += 1
    return s


def read_dds(dds):
    """Return (w, h, mips, faces, fmt, data) with data in rpk byte layout, unswizzled."""
    if dds[:4] != b"DDS " or struct.unpack_from("<I", dds, 4)[0] != 124:
        raise ValueError("not a DDS file")
    flags, h, w, _pitch, _depth, mips = struct.unpack_from("<IIIIII", dds, 8)
    pf_flags, fourcc, bits, rm, gm, bm, am = struct.unpack_from("<I4sIIIII", dds, 80)
    caps1, caps2 = struct.unpack_from("<II", dds, 108)
    mips = mips if (flags & 0x20000 and mips) else 1
    if caps2 & 0x200:
        if (caps2 & 0xFE00) != 0xFE00:
            raise ValueError("cube map must have all 6 faces")
        faces = 6
    else:
        faces = 1
    if caps2 & 0x200000:
        raise ValueError("volume DDS not supported")
    body = dds[128:]
    if pf_flags & 0x4:
        if fourcc == b"DX10":
            raise ValueError("DX10 header not supported; save as legacy DXT1/3/5")
        fmt = {b"DXT1": 0x09, b"DXT3": 0x0A, b"DXT5": 0x0B}.get(fourcc)
        if fmt is None:
            raise ValueError(f"unsupported fourcc {fourcc!r}")
        bpb = R.TEX_FMT[fmt][2]
        n = faces * sum(max(1, (max(1, w >> i) + 3) // 4) * max(1, (max(1, h >> i) + 3) // 4) * bpb
                        for i in range(mips))
        if len(body) < n:
            raise ValueError("DDS data shorter than its header says")
        return w, h, mips, faces, fmt, body[:n]
    npx = faces * sum(max(1, w >> i) * max(1, h >> i) for i in range(mips))
    if bits == 32 and pf_flags & 0x40:
        if len(body) < npx * 4:
            raise ValueError("DDS data shorter than its header says")
        has_a = bool(pf_flags & 0x1 and am)
        sh = [_mask_shift(m) for m in (am if has_a else 0, rm, gm, bm)]
        out = bytearray(npx * 4)
        src = memoryview(body)
        for i in range(npx):
            v = int.from_bytes(src[i * 4:i * 4 + 4], "little")
            o = i * 4
            out[o] = (v >> sh[0]) & 0xFF if sh[0] is not None else 0xFF
            out[o + 1] = (v >> sh[1]) & 0xFF
            out[o + 2] = (v >> sh[2]) & 0xFF
            out[o + 3] = (v >> sh[3]) & 0xFF
        return w, h, mips, faces, 0x01, bytes(out)
    if bits == 8 and pf_flags & 0x20000:
        if len(body) < npx:
            raise ValueError("DDS data shorter than its header says")
        return w, h, mips, faces, 0x0C, body[:npx]
    raise ValueError(f"unsupported DDS pixel format (flags 0x{pf_flags:x}, {bits} bpp); "
                     "use DXT1/DXT3/DXT5, 32-bit RGBA or L8")


def swizzle_all(data, w, h, bpp, mips, faces):
    out, pos = bytearray(), 0
    for _ in range(faces):
        mw, mh = w, h
        for _ in range(mips):
            n = mw * mh * bpp
            src = data[pos:pos + n]
            dst = bytearray(n)
            for y in range(mh):
                for x in range(mw):
                    s = (y * mw + x) * bpp
                    d = R._swz_index(x, y, mw, mh) * bpp
                    dst[d:d + bpp] = src[s:s + bpp]
            out += dst
            pos += n
            mw, mh = max(1, mw >> 1), max(1, mh >> 1)
    return bytes(out)


def dds_to_blob(orig_blob, dds):
    """Build a new texture blob from DDS bytes, keeping the original's id/kind/flag."""
    t = R.tex_header(orig_blob)
    w, h, mips, faces, fmt, data = read_dds(dds)
    if (t["kind"] == 2) != (faces == 6):
        raise ValueError("cube/2D mismatch with the original texture")
    if t["kind"] == 1:
        raise ValueError("volume textures are not supported")
    bpp = R.TEX_FMT[fmt][3]
    if bpp and t["flag"] == 1:
        if w & (w - 1) or h & (h - 1):
            raise ValueError("swizzled texture needs power-of-two width and height")
        data = swizzle_all(data, w, h, bpp, mips, faces)
    elif bpp and t["flag"] == 0 and R.pitched(t, bpp):
        # the original keeps the top mip's row pitch on every mip; do the same at the new size
        data = R.repitch(data, w, h, bpp, mips, faces, True)
    hdr = bytearray(orig_blob[:R.TEX_HDR])
    struct.pack_into(">HHHHBBBI", hdr, 28, w, h, 1, fmt, mips, t["kind"], t["flag"], len(data))
    return bytes(hdr) + data


# ---- rpk rebuild --------------------------------------------------------

def repack(data, entries, replace):
    """replace: {id: new_blob}. Returns the new file bytes."""
    first = min(e["offset"] for e in entries)
    out = bytearray(data[:first])
    for e in sorted(entries, key=lambda e: e["offset"]):
        blob = replace.get(e["id"], data[e["offset"]:e["offset"] + e["size"]])
        struct.pack_into(">II", out, e["pos"], len(blob), len(out))
        out += blob
    return bytes(out)


def _raw_table(data, h):
    """The entry table with raw string offsets: [(id, deps, name_offs, source_offs)], names, sources."""
    r = R.Reader(data, h["meta_start"] + 8 + 8 + 4 + 4)
    n_res, _nn, _nd, names_size, sources_size = (r.u32() for _ in range(5))
    r.u64()
    names, sources = r.take(names_size), r.take(sources_size)
    rows = []
    for _ in range(n_res):
        i = r.u64()
        r.u32(), r.u32()
        deps = [r.u64() for _ in range(r.u16())]
        no = [r.u32() for _ in range(r.u16())]
        so = [r.u32() for _ in range(r.u16())]
        rows.append([i, deps, no, so])
    return rows, bytearray(names), bytearray(sources)


def add_textures(data, adds):
    """adds: [(resource name, DDS bytes)]. Each becomes a new texture resource with a fresh id, made
    like the pack's first texture (same kind and swizzle flag), listed in the root package's deps.
    Its blob goes just before the root package's. Returns the new file bytes."""
    import random
    h, entries = R.parse(data)
    rows, names, sources = _raw_table(data, h)
    blobs = {e["id"]: data[e["offset"]:e["offset"] + e["size"]] for e in entries}
    order = [e["id"] for e in sorted(entries, key=lambda e: e["offset"])]
    like = next(e for e in entries if e["type"] == 5)
    taken = {e["id"] for e in entries}
    root = next(r for r in rows if r[0] == h["root_id"])
    have = {e["name"].lower() for e in entries if e["name"]}
    new_rows = []
    for name, dds in adds:
        if name.lower() in have:
            raise ValueError(f"{name}: the pack already has a resource of that name; replace it instead")
        while True:
            nid = (5 << 48) | random.getrandbits(48)
            if nid not in taken:
                break
        taken.add(nid)
        blob = bytearray(dds_to_blob(blobs[like["id"]], dds))
        struct.pack_into(">Q", blob, 8, nid)
        blobs[nid] = bytes(blob)
        no, so = len(names), len(sources)
        names += name.encode("latin-1") + b"\0"
        sources += name.encode("latin-1") + b"\0"
        new_rows.append([nid, [], [no], [so]])
        root[1].append(nid)
        order.insert(order.index(h["root_id"]) if h["root_id"] in order else len(order), nid)
    ri = rows.index(root)
    rows[ri:ri] = new_rows
    # table: everything from meta_start up to the names is fixed size; rebuild the rest
    tab = bytearray(_meta_head(data, h))
    tab += struct.pack(">IIIII", len(rows), sum(len(r[2]) for r in rows), sum(len(r[1]) for r in rows),
                       len(names), len(sources))
    tab += struct.pack(">Q", h["root_id"]) + names + sources
    pos = []
    for i, deps, no, so in rows:
        tab += struct.pack(">Q", i)
        pos.append(len(tab))
        tab += b"\0" * 8
        tab += struct.pack(">H", len(deps)) + b"".join(struct.pack(">Q", d) for d in deps)
        tab += struct.pack(">H", len(no)) + b"".join(struct.pack(">I", o) for o in no)
        tab += struct.pack(">H", len(so)) + b"".join(struct.pack(">I", o) for o in so)
    tab += struct.pack(">I", 0x99999999)
    head = bytearray(data[:h["meta_start"]])
    struct.pack_into(">I", head, h["meta_start"] - 8, len(tab))      # meta_size
    out = head + tab
    at = {}
    for i in order:
        at[i] = len(out)
        out += blobs[i]
    for (i, *_), p in zip(rows, pos):
        struct.pack_into(">II", out, h["meta_start"] + p, len(blobs[i]), at[i])
    return bytes(out)


def _meta_head(data, h):
    """meta_start .. the n_res field: EVOSBIG, rpk id, version, 0x11111111."""
    return data[h["meta_start"]:h["meta_start"] + 24]


def match(path, entries):
    base = os.path.basename(path)
    stem = base.split("_", 1)[0]
    if len(stem) == 16:
        try:
            i = int(stem, 16)
        except ValueError:
            i = None
        if i is not None:
            hit = [e for e in entries if e["id"] == i]
            if hit:
                return hit[0]
    hit = [e for e in entries if e["type"] == 5 and e["name"]
           and e["name"].replace("\\", "/").split("/")[-1].lower() == base.lower()]
    if len(hit) != 1:
        raise ValueError(f"{base}: {'no' if not hit else len(hit)} matching texture(s)")
    return hit[0]


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    src, dst, inputs = argv[0], argv[1], argv[2:]
    data = open(src, "rb").read()
    if inputs[0] == "--add":
        try:
            out = add_textures(data, [(os.path.basename(f), open(f, "rb").read()) for f in inputs[1:]])
        except (ValueError, OSError, struct.error) as ex:
            print(f"ERROR: {ex}; nothing written")
            return 1
        h2, e2 = R.parse(out)
        bad = R.check(out, h2, e2)
        if bad:
            print("new file failed checks:", *bad[:5], sep="\n  ")
            return 1
        os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
        open(dst, "wb").write(out)
        print(f"wrote {dst}: {len(inputs) - 1} texture(s) added, {len(data)} -> {len(out)} bytes")
        return 0
    h, entries = R.parse(data)
    files = []
    for p in inputs:
        if os.path.isdir(p):
            files += [os.path.join(p, f) for f in sorted(os.listdir(p)) if f.lower().endswith(".dds")]
        else:
            files.append(p)
    replace, errors = {}, 0
    for f in files:
        try:
            e = match(f, entries)
            if e["type"] != 5:
                raise ValueError(f"resource {e['id']:016x} is not a texture")
            old = data[e["offset"]:e["offset"] + e["size"]]
            new = dds_to_blob(old, open(f, "rb").read())
            replace[e["id"]] = new
            a, b = R.tex_header(old), R.tex_header(new)
            note = "" if (a["w"], a["h"], a["fmt"]) == (b["w"], b["h"], b["fmt"]) else \
                f"  (was {a['w']}x{a['h']} fmt 0x{a['fmt']:02x})"
            same = "  unchanged" if new == old else ""
            print(f"{e['id']:016x} {e['name']}: {b['w']}x{b['h']} fmt 0x{b['fmt']:02x} "
                  f"{b['mips']} mips{note}{same}")
        except (ValueError, OSError, struct.error) as ex:
            print(f"ERROR {f}: {ex}")
            errors += 1
    if errors:
        print(f"{errors} error(s); nothing written")
        return 1
    out = repack(data, entries, replace)
    h2, e2 = R.parse(out)
    bad = R.check(out, h2, e2)
    if bad:
        print("repacked file failed checks:", *bad[:5], sep="\n  ")
        return 1
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    with open(dst, "wb") as fh:
        fh.write(out)
    print(f"wrote {dst}: {len(replace)} texture(s) replaced, {len(data)} -> {len(out)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
