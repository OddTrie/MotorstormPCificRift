"""Export meshes from an .rpk to Wavefront OBJ, and write edited OBJs back.

    python tools/rpk_mesh.py <pack.rpk> --list [filter]
    python tools/rpk_mesh.py <pack.rpk> --export <dir> [filter]
    python tools/rpk_mesh.py <pack.rpk> --import <dir> <out.rpk>

`filter` is text in the mesh name or a 16-hex resource id. Each mesh becomes
<dir>/<mesh id>_<name>.obj with one group per draw call (usemtl = the draw's
material). Positions are in the mesh's own space, as stored.

Import reads every <id>_*.obj in <dir>. When the vertex count and faces are
unchanged, positions, normals and UVs are written back in place. Draws whose
faces changed (added, deleted or new vertices) get new vertices appended to
their vertex buffer and a new index range; colours and other attributes the
OBJ doesn't carry are copied from the nearest old vertex. Keep the 'drawN'
groups (or their materials) so each face lands in a draw. In Blender, import
with "Keep Vert Order"/split by group off, and export with only "Apply
Modifiers", "Include UVs", "Write Normals" ticked. Vertex buffers can be
shared between meshes (LODs often share one), so editing one changes the others.

The mesh bounds are recomputed, and the rigid-body collision of the edited
objects (havok, see rpk_havok.py) gets the same affine change as the mesh:
moved, scaled, stretched or sheared objects stay solid where they now stand.
Collision follows a best fit, so a reshaped (not just transformed) mesh keeps
its old collision shape, moved along. Terrain collision is not changed.

Geometry resources (big-endian, after the 16-byte "EVOSBIG "+id blob header):
  0x02 vertex format  u16 ver, u16 0, u8 n, n x (usage, type, index, 0, 0)
  0x03 vertex buffer  u16 1, u16 0, u32 stride, u32 count, packed vertices
  0x04 index buffer   u16 1, u16 0, u32 elem size (2), u32 count, u16 indices
  0x08 mesh           header, then per draw 44 bytes: 00 50 04 00, vb id,
                      05, ib id, 02 05 00, u32 vmin, vmax, index start, count,
                      then a 125-byte bounds tail: 9 x 00, 03 00, sphere (centre
                      xyz, radius), 01, oriented box (centre xyz, 3x3 axes,
                      half extents), 00 00 00 01 02, aabb (centre xyz, half
                      extents), f32 ?, u32 ?   (all floats big-endian)
Index buffers hold triangle strips with 0xFFFF restarts. When positions change,
import recomputes the bounds of every mesh drawing from the edited buffers, so
the game doesn't cull the new shape by the old size.
"""
import math, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpk_inspect as rpk
import rpk_havok

T_FMT, T_VB, T_IB, T_MESH = 0x02, 0x03, 0x04, 0x08
USAGE = {1: "pos", 2: "normal", 5: "uv", 6: "colour"}
# attribute type -> (byte size, decoder, encoder)


def _half3(b, o): return struct.unpack_from(">3e", b, o)
def _float3(b, o): return struct.unpack_from(">3f", b, o)
def _half2(b, o): return struct.unpack_from(">2e", b, o)
def _float2(b, o): return struct.unpack_from(">2f", b, o)


def _sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def _cmp(b, o):
    """PS3 CMP normal: x 11 bits, y 11 bits, z 10 bits, signed, low to high."""
    n = struct.unpack_from(">I", b, o)[0]
    return (_sext(n & 0x7FF, 11) / 1023, _sext((n >> 11) & 0x7FF, 11) / 1023, _sext(n >> 22, 10) / 511)


def _enc_cmp(v):
    x, y, z = v
    l = math.sqrt(x * x + y * y + z * z) or 1.0
    x, y, z = x / l, y / l, z / l
    xi = max(-1023, min(1023, round(x * 1023))) & 0x7FF
    yi = max(-1023, min(1023, round(y * 1023))) & 0x7FF
    zi = max(-511, min(511, round(z * 511))) & 0x3FF
    return struct.pack(">I", xi | (yi << 11) | (zi << 22))


def _ubyte4(b, o): return tuple(b[o:o + 4])


TYPES = {
    0x05: (6, _half3, lambda v: struct.pack(">3e", *v)),
    0x09: (12, _float3, lambda v: struct.pack(">3f", *v)),
    0x04: (4, _half2, lambda v: struct.pack(">2e", *v)),
    0x06: (8, _float2, lambda v: struct.pack(">2f", *v)),
    0x10: (4, _cmp, _enc_cmp),
    0x12: (4, _ubyte4, lambda v: bytes(v)),
}


def blob(data, e):
    return data[e["offset"]:e["offset"] + e["size"]]


def vertex_format(b):
    """[(usage, type, usage index, byte offset)], stride"""
    n, off, out = b[0x14], 0, []
    for i in range(n):
        u, t, ui = b[0x15 + 5 * i:0x18 + 5 * i]
        out.append((u, t, ui, off))
        off += TYPES[t][0]
    return out, off


class VB:
    def __init__(self, data, e, fmt_blob):
        b = blob(data, e)
        self.e = e
        self.stride, self.count = struct.unpack_from(">II", b, 0x14)
        self.attrs, size = vertex_format(fmt_blob)
        if size != self.stride:
            raise ValueError(f"vb {e['id']:016x}: format size {size} != stride {self.stride}")
        self.base = e["offset"] + 0x1C        # file offset of vertex 0

    def attr(self, usage, index=0):
        for u, t, ui, off in self.attrs:
            if u == usage and ui == index:
                return t, off
        return None

    def read(self, data, usage, index=0):
        a = self.attr(usage, index)
        if not a:
            return None
        t, off = a
        dec = TYPES[t][1]
        return [dec(data, self.base + i * self.stride + off) for i in range(self.count)]


def ib_indices(data, e):
    b = blob(data, e)
    size, count = struct.unpack_from(">II", b, 0x14)
    if size != 2:
        raise ValueError(f"ib {e['id']:016x}: element size {size}")
    return struct.unpack_from(f">{count}H", b, 0x1C)


def draws(b):
    """[(vb id, ib id, vmin, vmax, index start, index count)] from a mesh blob"""
    n = struct.unpack_from(">H", b, 0x18)[0]
    out = []
    for i in range(n):
        p = 0x1E + 44 * i
        if b[p:p + 4] != b"\x00\x50\x04\x00":
            raise ValueError(f"unexpected draw record at {p:#x}")
        vb = struct.unpack_from(">Q", b, p + 4)[0]
        ib = struct.unpack_from(">Q", b, p + 13)[0]
        vmin, vmax, start, count = struct.unpack_from(">4I", b, p + 23)
        out.append((vb, ib, vmin, vmax, start, count))
    return out


def strip_to_tris(idx):
    tris, run = [], []
    for i in list(idx) + [0xFFFF]:
        if i != 0xFFFF:
            run.append(i)
            continue
        for k in range(len(run) - 2):
            a, b, c = run[k], run[k + 1], run[k + 2]
            if a == b or b == c or a == c:
                continue
            tris.append((a, b, c) if k % 2 == 0 else (b, a, c))
        run = []
    return tris


class Pack:
    def __init__(self, path):
        self.path = path
        self.load(open(path, "rb").read())

    def load(self, data):
        self.data = bytearray(data)
        self.h, self.entries = rpk.parse(bytes(self.data))
        self.byid = {e["id"]: e for e in self.entries}
        self._vbs = {}

    def vb(self, vid):
        if vid not in self._vbs:
            e = self.byid[vid]
            self._vbs[vid] = VB(self.data, e, blob(self.data, self.byid[e["deps"][0]]))
        return self._vbs[vid]

    def meshes(self, flt=None):
        for e in self.entries:
            if e["type"] != T_MESH:
                continue
            if flt and flt.lower() not in e["name"].lower() and flt.lower() != f"{e['id']:016x}":
                continue
            yield e

    def mesh(self, e):
        """(draw list, vb ids in order, material names per draw)"""
        ds = draws(blob(self.data, e))
        vbs = [d for d in e["deps"] if self.byid.get(d, {}).get("type") == T_VB]
        mats = [self.byid[d]["name"] for d in e["deps"] if self.byid.get(d, {}).get("type") == 0x07]
        return ds, vbs, mats


def short_name(e):
    parts = [p for p in e["name"].split("|") if p]
    return parts[-1] if parts else "mesh"


def obj_name(e):
    return f"{e['id']:016x}_{re.sub(r'[^A-Za-z0-9_.-]', '_', short_name(e))}.obj"


def export(pack, out, flt):
    os.makedirs(out, exist_ok=True)
    n = 0
    for e in pack.meshes(flt):
        ds, vbs, mats = pack.mesh(e)
        lines = [f"# {e['name']}", f"# mesh {e['id']:016x} in {os.path.basename(pack.path)}",
                 "# faces are read back: keep the drawN groups (or their materials)", "mtllib materials.mtl"]
        base = {}
        total = 0
        for vid in vbs:
            v = pack.vb(vid)
            base[vid] = total
            total += v.count
            pos = v.read(pack.data, 1)
            nrm = v.read(pack.data, 2)
            uv = v.read(pack.data, 5)
            lines.append(f"# vb {vid:016x} {v.count} vertices")
            lines += [f"v {x:.6f} {y:.6f} {z:.6f}" for x, y, z in pos]
            lines += [f"vt {u:.6f} {1 - w:.6f}" for u, w in uv] if uv else ["vt 0 0"] * v.count
            lines += [f"vn {x:.4f} {y:.4f} {z:.4f}" for x, y, z in nrm] if nrm else ["vn 0 1 0"] * v.count
        for i, (vid, iid, vmin, vmax, start, count) in enumerate(ds):
            idx = ib_indices(pack.data, pack.byid[iid])[start:start + count]
            mat = mats[i] if i < len(mats) else f"draw{i}"
            lines += [f"g draw{i}", f"usemtl {mat}"]
            o = base[vid] + 1
            for a, b, c in strip_to_tris(idx):
                lines.append(f"f {a+o}/{a+o}/{a+o} {b+o}/{b+o}/{b+o} {c+o}/{c+o}/{c+o}")
        open(os.path.join(out, obj_name(e)), "w").write("\n".join(lines) + "\n")
        for m in mats:
            if m not in _mtl:
                _mtl[m] = None
        n += 1
    with open(os.path.join(out, "materials.mtl"), "w") as f:
        for m in _mtl:
            f.write(f"newmtl {m}\nKd 0.7 0.7 0.7\n\n")
    print(f"exported {n} meshes to {out}")


_mtl = {}


def read_obj(path):
    """v, vt, vn, faces. faces: [(group, material, [(vi, ti, ni), ...])], 0-based, -1 where absent."""
    v, vt, vn, faces = [], [], [], []
    g = mtl = None
    for line in open(path):
        p = line.split()
        if not p:
            continue
        k = p[0]
        if k == "v":
            v.append(tuple(map(float, p[1:4])))
        elif k == "vt":
            vt.append(tuple(map(float, p[1:3])))
        elif k == "vn":
            vn.append(tuple(map(float, p[1:4])))
        elif k in ("g", "o"):
            g = p[1] if len(p) > 1 else None
        elif k == "usemtl":
            mtl = p[1] if len(p) > 1 else None
        elif k == "f":
            cs = []
            for c in p[1:]:
                s = c.split("/")
                idx = []
                for j, n in enumerate((len(v), len(vt), len(vn))):
                    x = int(s[j]) if j < len(s) and s[j] else 0
                    idx.append(x - 1 if x > 0 else n + x if x < 0 else -1)
                cs.append(tuple(idx))
            faces.append((g, mtl, cs))
    return v, vt, vn, faces


def _close(a, b, tol):
    return all(abs(x - y) <= tol * max(1.0, abs(y)) for x, y in zip(a, b))


def _tail(b, n_draws):
    t0 = 0x1E + 44 * n_draws
    t = b[t0:]
    if len(t) == 125 and t[9:11] == bytes([3, 0]) and t[27] == 1 and t[88:91] == bytes(3) and t[91] in (0, 1) and t[92] == 2:
        return t0
    return None


def update_bounds(pack, e):
    """Rewrite a mesh's sphere/box/aabb from the vertices its draws use. False if the layout is unknown."""
    b = blob(pack.data, e)
    ds = draws(b)
    t0 = _tail(b, len(ds))
    if t0 is None:
        return False
    pts = []
    for vid, iid, vmin, vmax, start, count in ds:
        pos = pack.vb(vid).read(pack.data, 1)
        pts += [pos[i] for i in set(ib_indices(pack.data, pack.byid[iid])[start:start + count]) - {0xFFFF}]
    if not pts:
        return False
    lo = [min(q[i] for q in pts) for i in range(3)]
    hi = [max(q[i] for q in pts) for i in range(3)]
    c = [(l + h) / 2 for l, h in zip(lo, hi)]
    half = [(h - l) / 2 for l, h in zip(lo, hi)]
    r = max(math.dist(q, c) for q in pts)
    o = e["offset"] + t0
    struct.pack_into(">4f", pack.data, o + 11, *c, r)
    struct.pack_into(">15f", pack.data, o + 28, *c, 1, 0, 0, 0, 1, 0, 0, 0, 1, *half)
    struct.pack_into(">6f", pack.data, o + 93, *c, *half)
    return True


def _canon(t):
    """A triangle rotated so its smallest index comes first (winding kept)."""
    i = t.index(min(t))
    return t[i:] + t[:i]


class _Nearest:
    """Nearest point lookup on a uniform grid."""
    def __init__(self, pts):          # [(key, (x, y, z))]
        lo = [min(q[1][i] for q in pts) for i in range(3)]
        hi = [max(q[1][i] for q in pts) for i in range(3)]
        self.lo = lo
        self.cell = max(max(h - l for l, h in zip(lo, hi)) / max(1, round(len(pts) ** (1 / 3))), 1e-6)
        self.grid = {}
        for k, q in pts:
            self.grid.setdefault(self._c(q), []).append((k, q))

    def _c(self, q):
        return tuple(int((q[i] - self.lo[i]) // self.cell) for i in range(3))

    def find(self, q):
        cx, cy, cz = self._c(q)
        best, bd, r = None, math.inf, 0
        while r <= 1000:
            for x in range(cx - r, cx + r + 1):
                for y in range(cy - r, cy + r + 1):
                    for z in range(cz - r, cz + r + 1):
                        if max(abs(x - cx), abs(y - cy), abs(z - cz)) != r:
                            continue
                        for k, p in self.grid.get((x, y, z), ()):
                            d = math.dist(p, q)
                            if d < bd:
                                best, bd = k, d
            if best is not None and bd <= r * self.cell:
                break
            r += 1
        return best


def _draw_of(g, mtl, mats, n):
    """Which draw a face belongs to: a group named ...drawN, else its material."""
    for name in (g, mtl):
        m = re.search(r"draw(\d+)$", name or "")
        if m and int(m.group(1)) < n:
            return int(m.group(1))
    if mtl:
        plain = re.sub(r"\.\d{3}$", "", mtl)
        for i, mt in enumerate(mats):
            if mt in (mtl, plain):
                return i
    return 0 if n == 1 else None


def _set(rec, vb, usage, val):
    a = vb.attr(usage)
    if a and val is not None:
        size, _, enc = TYPES[a[0]]
        rec[a[1]:a[1] + size] = enc((val[0], 1 - val[1]) if usage == 5 else val)


def import_dir(pack, src, dst):
    changed = 0
    moved = set()          # vb ids whose positions changed in place
    rebuilt = set()        # mesh ids whose draws now point at appended data
    vb_add = {}            # vb id -> bytearray of appended vertices
    ib_add = {}            # ib id -> list of appended indices
    orig = bytes(pack.data)  # LODs share vertex buffers: fit against the untouched positions
    fits = {}              # mesh id -> affine fit of old onto new positions, for the collision
    for f in sorted(os.listdir(src)):
        m = re.match(r"([0-9a-f]{16})_.*\.obj$", f)
        if not m:
            continue
        mid = int(m.group(1), 16)
        e = pack.byid.get(mid)
        if not e or e["type"] != T_MESH:
            sys.exit(f"{f}: no mesh {m.group(1)} in this pack")
        ds, vbs, mats = pack.mesh(e)
        v, vt, vn, faces = read_obj(os.path.join(src, f))
        base, want = {}, 0
        for vid in vbs:
            base[vid] = want
            want += pack.vb(vid).count
        same_count = len(v) == want
        oldpos = [q for vid in vbs for q in pack.vb(vid).read(orig, 1)]

        # faces -> triangles per draw, keeping each corner's (vi, ti, ni)
        tris = [[] for _ in ds]
        for g, mtl, cs in faces:
            d = _draw_of(g, mtl, mats, len(ds))
            if d is None:
                sys.exit(f"{f}: a face in group '{g}', material '{mtl}' matches no draw. Keep the "
                         f"'drawN' groups or the materials ({', '.join(mats)})")
            if any(c[0] < 0 or c[0] >= len(v) for c in cs):
                sys.exit(f"{f}: a face uses a vertex that doesn't exist")
            for k in range(1, len(cs) - 1):
                tris[d].append((cs[0], cs[k], cs[k + 1]))

        # Per-vertex uv/normal: by index when the file lines up, then from the face corners
        uv_of, n_of = {}, {}
        if len(vt) == len(v) and all(c[1] in (c[0], -1) for _, _, cs in faces for c in cs):
            uv_of = dict(enumerate(vt))
        if len(vn) == len(v) and all(c[2] in (c[0], -1) for _, _, cs in faces for c in cs):
            n_of = dict(enumerate(vn))
        for ts in tris:
            for t in ts:
                for vi, ti, ni in t:
                    if ti >= 0:
                        uv_of[vi] = vt[ti]
                    if ni >= 0:
                        n_of[vi] = vn[ni]

        # Draws whose triangles changed get new vertices and indices; the rest are edited in place
        redo = []
        for i, (vid, iid, vmin, vmax, start, count) in enumerate(ds):
            o = base[vid]
            old = sorted(_canon((a + o, b + o, c + o))
                         for a, b, c in strip_to_tris(ib_indices(pack.data, pack.byid[iid])[start:start + count]))
            new = sorted(_canon(tuple(c[0] for c in t)) for t in tris[i] if len({c[0] for c in t}) == 3)
            if not same_count or old != new:
                redo.append(i)

        n_mesh = 0
        if same_count:
            pos_of = dict(enumerate(v))
            for vid in vbs:
                vb, o = pack.vb(vid), base[vid]
                for usage, vals, conv in ((1, pos_of, lambda p: p),
                                          (5, uv_of, lambda t: (t[0], 1 - t[1])),
                                          (2, n_of, lambda nn: nn)):
                    a = vb.attr(usage)
                    if not a:
                        continue
                    t, off = a
                    size, dec, enc = TYPES[t]
                    tol = {0x05: 1e-3, 0x04: 1e-3, 0x10: 2e-3}.get(t, 1e-5)
                    for i in range(vb.count):
                        if o + i not in vals:
                            continue
                        new = conv(vals[o + i])
                        p = vb.base + i * vb.stride + off
                        # against the original: meshes sharing a vertex buffer must not undo each other's edits
                        if _close(new, dec(orig, p), tol * 4 if usage == 2 else tol):
                            continue
                        pack.data[p:p + size] = enc(new)
                        n_mesh += 1
                        if usage == 1:
                            moved.add(vid)

        added_v = added_t = 0
        for i in redo:
            vid, iid, vmin, vmax, start, count = ds[i]
            vb = pack.vb(vid)
            used = sorted(set(ib_indices(pack.data, pack.byid[iid])[start:start + count]) - {0xFFFF})
            opos = vb.read(pack.data, 1)
            near = _Nearest([(j, opos[j]) for j in used]) if used else None
            add = vb_add.setdefault(vid, bytearray())
            first = vb.count + len(add) // vb.stride
            new_of, idx = {}, []
            for t in tris[i]:
                tri = []
                for vi, ti, ni in t:
                    key = (vi, ti, ni)
                    if key not in new_of:
                        q = v[vi]
                        if same_count and base[vid] <= vi < base[vid] + vb.count:
                            tmpl = vi - base[vid]          # the vertex this one was
                        elif near:
                            tmpl = near.find(q)            # copy colour etc. from the closest old vertex
                        else:
                            sys.exit(f"{f}: draw{i} has no old vertices to copy colours etc. from")
                        rec = bytearray(pack.data[vb.base + tmpl * vb.stride:vb.base + (tmpl + 1) * vb.stride])
                        _set(rec, vb, 1, q)
                        _set(rec, vb, 5, vt[ti] if ti >= 0 else uv_of.get(vi))
                        _set(rec, vb, 2, vn[ni] if ni >= 0 else n_of.get(vi))
                        new_of[key] = first + len(new_of)
                        if new_of[key] > 0xFFFE:
                            sys.exit(f"{f}: vertex buffer {vid:016x} would pass 65535 vertices "
                                     "(indices are 16-bit). Use fewer vertices")
                        add += rec
                    tri.append(new_of[key])
                if len(set(tri)) == 3:
                    idx += tri + [0xFFFF]
                    added_t += 1
            if not idx:                      # nothing left to draw: one degenerate triangle
                idx = [vmin, vmin, vmin, 0xFFFF]
            idx.pop()
            ie = pack.byid[iid]
            iadd = ib_add.setdefault(iid, [])
            istart = struct.unpack_from(">I", pack.data, ie["offset"] + 0x18)[0] + len(iadd)
            iadd += idx
            real = [x for x in idx if x != 0xFFFF]
            struct.pack_into(">4I", pack.data, e["offset"] + 0x1E + 44 * i + 23,
                             min(real), max(real), istart, len(idx))
            added_v += len(new_of)
            rebuilt.add(mid)
        if any(not _close(p, q, 1e-4) for p, q in zip(oldpos, v)) or not same_count:
            fits[mid] = rpk_havok.fit(oldpos, v)
        msg = f"{f}: {n_mesh} attribute values changed in place"
        if redo:
            msg += f"; rebuilt draw {','.join(map(str, redo))}: {added_t} triangles, {added_v} new vertices"
        print(msg)
        changed += n_mesh + added_v

    if vb_add or ib_add:                     # grow the buffers; the blobs after them move along
        import rpk_pack
        replace = {}
        for vid, add in vb_add.items():
            nb = bytearray(blob(pack.data, pack.byid[vid])) + add
            stride, n = struct.unpack_from(">II", nb, 0x14)
            struct.pack_into(">I", nb, 0x18, n + len(add) // stride)
            replace[vid] = bytes(nb)
        for iid, add in ib_add.items():
            nb = bytearray(blob(pack.data, pack.byid[iid])) + struct.pack(f">{len(add)}H", *add)
            struct.pack_into(">I", nb, 0x18, struct.unpack_from(">I", nb, 0x18)[0] + len(add))
            replace[iid] = bytes(nb)
        pack.load(rpk_pack.repack(bytes(pack.data), pack.entries, replace))
        bad = rpk.check(bytes(pack.data), pack.h, pack.entries)
        if bad:
            sys.exit("repacked file failed checks:\n  " + "\n  ".join(bad[:5]))

    if fits:
        meshes = [(m["id"], m["name"], sum(pack.vb(x).count for x in pack.mesh(m)[1])) for m in pack.meshes()]
        rpk_havok.update(pack.data, pack.entries, meshes, fits)

    nb = skipped = 0
    for e in pack.meshes():
        if e["id"] in rebuilt or moved & set(pack.mesh(e)[1]):
            if update_bounds(pack, e):
                nb += 1
            else:
                skipped += 1
    if nb or skipped:
        print(f"updated bounds of {nb} meshes" + (f" ({skipped} with an unknown layout left as they were)"
                                                  if skipped else ""))
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    open(dst, "wb").write(pack.data)
    print(f"wrote {dst} ({changed} values changed)")


def list_meshes(pack, flt):
    for e in pack.meshes(flt):
        ds, vbs, mats = pack.mesh(e)
        nv = sum(pack.vb(x).count for x in vbs)
        nt = sum(len(strip_to_tris(ib_indices(pack.data, pack.byid[d[1]])[d[4]:d[4] + d[5]])) for d in ds)
        print(f"{e['id']:016x}  {nv:6d} verts {nt:6d} tris {len(ds)} draws  {short_name(e)}")


def main(argv):
    if len(argv) < 2 or argv[1] not in ("--list", "--export", "--import"):
        sys.exit(__doc__)
    pack = Pack(argv[0])
    if argv[1] == "--list":
        list_meshes(pack, argv[2] if len(argv) > 2 else None)
    elif argv[1] == "--export":
        export(pack, argv[2], argv[3] if len(argv) > 3 else None)
    else:
        if len(argv) != 4:
            sys.exit(__doc__)
        import_dir(pack, argv[2], argv[3])


if __name__ == "__main__":
    main(sys.argv[1:])
