"""Keep a track's Havok collision in step with edited meshes.

    python tools/rpk_havok.py <pack.rpk> --list [filter]

rpk_mesh.py --import calls update() for every mesh whose positions changed.
The collision lives in the pack's 0x0A resource: a Havok 5.5 packfile
(big-endian, 4-byte pointers). Every prop instance is its own rigid body,
named after the collision node in its mesh's name plus instance digits
(mesh |hj_palmtree_medium01c_COL1|...  ->  body hj_palmtree_medium01c_COL11389).
All instances of one prop share one shape tree, in the mesh's own space.

An edit is fitted as one affine map (scale / stretch / rotate / move) of the
old vertices onto the new ones, and that map is applied to the shape tree:
capsules, cylinders, convex hulls, transform wrappers and lists are updated
exactly (a capsule's radius by the stretch across its axis); boxes and spheres
only when the map keeps their shape. MOPP trees can't be rebuilt here, so a
changed body is pointed at the MOPP's child list instead (the game already uses
plain lists for many bodies). Triangle-mesh collision (terrain, water) is not
touched. Everything is patched in place, at the same size.
"""
import math, os, re, struct, sys

T_HAVOK = 0x0A
MAGIC = bytes.fromhex("57e0e05710c0c010")


class Skip(Exception):
    pass


# ---- small 3x3 maths (row-major lists) ----

def mv(M, v): return [sum(M[i][k] * v[k] for k in range(3)) for i in range(3)]
def mm(A, B): return [[sum(A[i][k] * B[k][j] for k in range(3)) for j in range(3)] for i in range(3)]
def tr(M): return [list(r) for r in zip(*M)]
def add(a, b): return [x + y for x, y in zip(a, b)]
def sub(a, b): return [x - y for x, y in zip(a, b)]
def dot(a, b): return sum(x * y for x, y in zip(a, b))
def norm(a): return math.sqrt(dot(a, a))
def cross(a, b): return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def unit(a):
    n = norm(a)
    return [x / n for x in a] if n > 1e-12 else [0.0, 0.0, 0.0]


def inv(M):
    a, b, c = M
    det = dot(a, cross(b, c))
    if abs(det) < 1e-12:
        raise Skip("the edit flattens the mesh")
    return tr([[x / det for x in cross(b, c)], [x / det for x in cross(c, a)], [x / det for x in cross(a, b)]])


def perp(d):
    d = unit(d)
    u = unit(cross(d, [1, 0, 0] if abs(d[0]) < 0.9 else [0, 1, 0]))
    return u, cross(d, u)


def solve(A, b):
    n = len(b)
    A = [list(r) + [b[i]] for i, r in enumerate(A)]
    for c in range(n):
        p = max(range(c, n), key=lambda r: abs(A[r][c]))
        if abs(A[p][c]) < 1e-12:
            return None
        A[c], A[p] = A[p], A[c]
        for r in range(n):
            if r != c:
                f = A[r][c] / A[c][c]
                A[r] = [x - f * y for x, y in zip(A[r], A[c])]
    return [A[i][n] / A[i][i] for i in range(n)]


def fit(old, new):
    """(M, t, how) mapping old points onto new: least squares when the points pair up, else bounding box."""
    def box(pts):
        lo = [min(q[i] for q in pts) for i in range(3)]
        hi = [max(q[i] for q in pts) for i in range(3)]
        return lo, hi
    nlo, nhi = box(new)
    size = max(norm(sub(nhi, nlo)), 1e-6)
    if len(old) == len(new) and len(old) >= 4:
        step = max(1, len(old) // 20000)
        P = [(list(o) + [1.0], n) for o, n in zip(old[::step], new[::step])]
        XtX = [[sum(p[0][i] * p[0][j] for p in P) for j in range(4)] for i in range(4)]
        W = []
        for k in range(3):
            w = solve(XtX, [sum(p[0][i] * p[1][k] for p in P) for i in range(4)])
            if w is None:
                break
            W.append(w)
        if len(W) == 3:
            M = [w[:3] for w in W]
            t = [w[3] for w in W]
            err = max(norm(sub(add(mv(M, o), t), n)) for o, n in zip(old, new))
            if err <= 0.05 * size:
                return M, t, "exact" if err <= 0.002 * size else "best fit"
    olo, ohi = box(old)
    s = [(nh - nl) / (oh - ol) if oh - ol > 1e-6 else 1.0 for nl, nh, ol, oh in zip(nlo, nhi, olo, ohi)]
    M = [[s[0], 0, 0], [0, s[1], 0], [0, 0, s[2]]]
    t = [nl - si * ol for nl, si, ol in zip(nlo, s, olo)]
    return M, t, "approximate (bounding box)"


def is_identity(M, t, eps=1e-5):
    return all(abs(M[i][j] - (i == j)) < eps for i in range(3) for j in range(3)) and norm(t) < eps


# ---- packfile ----

class Havok:
    def __init__(self, data, base):
        """data: the whole .rpk (bytearray, patched in place); base: file offset of the packfile."""
        self.d, self.base = data, base
        ns = struct.unpack_from(">i", data, base + 20)[0]
        self.sec = []
        for s in range(ns):
            o = base + 0x40 + 48 * s
            st, lf, gf, vf, ex = struct.unpack_from(">5I", data, o + 20)
            self.sec.append((st, lf, gf, vf, ex))
        st, lf = self.sec[0][:2]
        names, p = {}, base + st
        while p + 5 < base + st + lf and data[p:p + 4] != b"\xff" * 4:
            q = data.index(b"\0", p + 5)
            names[p + 5 - base - st] = data[p + 5:q].decode()
            p = q + 1
        self.objs, self.ptr, self.gfix = {}, {}, {}
        for si, (st, lf, gf, vf, ex) in enumerate(self.sec):
            a = base + st
            for o in range(lf, gf, 8):
                src, dst = struct.unpack_from(">ii", data, a + o)
                if src != -1:
                    self.ptr[(si, src)] = (si, dst)
            for o in range(gf, vf, 12):
                src, ds, dst = struct.unpack_from(">iii", data, a + o)
                if src != -1:
                    self.ptr[(si, src)] = (ds, dst)
                    self.gfix[(si, src)] = a + o
            for o in range(vf, ex, 12):
                src, cs, co = struct.unpack_from(">iii", data, a + o)
                if src != -1:
                    self.objs[(si, src)] = names[co]

    def at(self, ref, k=0):
        return self.base + self.sec[ref[0]][0] + ref[1] + k

    def f(self, ref, k, n=4):
        return list(struct.unpack_from(f">{n}f", self.d, self.at(ref, k)))

    def i32(self, ref, k):
        return struct.unpack_from(">i", self.d, self.at(ref, k))[0]

    def child(self, ref, k):
        c = self.ptr.get((ref[0], ref[1] + k))
        if c is None:
            raise Skip(f"null pointer in {self.objs.get(ref)}")
        return c

    def cstr(self, ref, k):
        c = self.ptr.get((ref[0], ref[1] + k))
        if not c:
            return None
        a = self.at(c)
        return self.d[a:self.d.index(b"\0", a)].decode(errors="replace")

    def bodies(self):
        """[(ref, name, shape ref)]"""
        out = []
        for ref, cn in self.objs.items():
            if cn == "hkpRigidBody":
                out.append((ref, self.cstr(ref, 112) or "", self.ptr.get((ref[0], ref[1] + 16))))
        return sorted(out, key=lambda b: b[1])


def find(pack_data, entries):
    for e in entries:
        if e["type"] == T_HAVOK:
            i = bytes(pack_data[e["offset"]:e["offset"] + min(e["size"], 256)]).find(MAGIC)
            if i >= 0:
                return Havok(pack_data, e["offset"] + i)
    return None


# ---- shape transforms: each returns the shape's new convex radius; writes go to w {file offset: bytes} ----

def _put(w, h, ref, k, vals):
    w[h.at(ref, k)] = struct.pack(f">{len(vals)}f", *vals)


def _rscale(L, axis):
    u1, u2 = perp(axis)
    return math.sqrt(norm(mv(L, u1)) * norm(mv(L, u2)))


def xform(h, ref, L, t, w):
    cn = h.objs.get(ref)
    if cn == "hkpMoppBvTreeShape":
        return xform(h, h.child(ref, 52), L, t, w)
    if cn == "hkpListShape":
        arr, n = h.child(ref, 24), h.i32(ref, 28)
        for i in range(n):
            xform(h, h.child(arr, 16 * i), L, t, w)
        half, c = h.f(ref, 48), h.f(ref, 64)
        pts = [add(mv(L, [c[0] + sx * half[0], c[1] + sy * half[1], c[2] + sz * half[2]]), t)
               for sx in (-1, 1) for sy in (-1, 1) for sz in (-1, 1)]
        lo = [min(q[i] for q in pts) for i in range(3)]
        hi = [max(q[i] for q in pts) for i in range(3)]
        _put(w, h, ref, 48, [(b - a) / 2 for a, b in zip(lo, hi)] + [half[3]])
        _put(w, h, ref, 64, [(b + a) / 2 for a, b in zip(lo, hi)] + [c[3]])
        return None
    if cn == "hkpConvexTransformShape":
        cols = [h.f(ref, 32 + 16 * i)[:3] for i in range(3)]       # hkRotation is column-major
        R = tr(cols)
        T = h.f(ref, 80)
        r = xform(h, h.child(ref, 24), mm(tr(R), mm(L, R)), [0, 0, 0], w)
        _put(w, h, ref, 80, add(mv(L, T[:3]), t) + [T[3]])
        if r is not None:
            _put(w, h, ref, 16, [r])
        return r
    if cn == "hkpConvexTranslateShape":
        T = h.f(ref, 32)
        r = xform(h, h.child(ref, 24), L, [0, 0, 0], w)
        _put(w, h, ref, 32, add(mv(L, T[:3]), t) + [T[3]])
        if r is not None:
            _put(w, h, ref, 16, [r])
        return r
    if cn == "hkpCapsuleShape":
        r = h.f(ref, 16, 1)[0]
        A, B = h.f(ref, 32)[:3], h.f(ref, 48)[:3]
        r *= _rscale(L, sub(B, A))
        _put(w, h, ref, 16, [r])
        _put(w, h, ref, 32, add(mv(L, A), t) + [r])
        _put(w, h, ref, 48, add(mv(L, B), t) + [r])
        return r
    if cn == "hkpCylinderShape":
        r, cr = h.f(ref, 16, 2)
        A, B, p1 = h.f(ref, 32)[:3], h.f(ref, 48)[:3], h.f(ref, 64)[:3]
        cr *= _rscale(L, sub(B, A))
        A2, B2 = add(mv(L, A), t), add(mv(L, B), t)
        ax = unit(sub(B2, A2))
        q = mv(L, p1)
        q1 = unit(sub(q, [ax[i] * dot(q, ax) for i in range(3)]))
        if norm(q1) == 0:
            q1 = perp(ax)[0]
        _put(w, h, ref, 20, [cr])
        _put(w, h, ref, 32, A2 + [cr + r])
        _put(w, h, ref, 48, B2 + [cr + r])
        _put(w, h, ref, 64, q1 + [0.0])
        _put(w, h, ref, 80, cross(ax, q1) + [0.0])
        return r
    if cn == "hkpConvexVerticesShape":
        r = h.f(ref, 16, 1)[0]
        va, n = h.child(ref, 64), h.i32(ref, 76)
        nb = h.i32(ref, 68)
        pts = []
        for b in range(nb):
            blk = h.f(va, 48 * b, 12)
            vs = [add(mv(L, [blk[j], blk[4 + j], blk[8 + j]]), t) for j in range(4)]
            _put(w, h, va, 48 * b, [v[0] for v in vs] + [v[1] for v in vs] + [v[2] for v in vs])
            pts += vs[:max(0, min(4, n - 4 * b))]
        Li = tr(inv(L))
        pa, pn = h.child(ref, 80), h.i32(ref, 84)
        for i in range(pn):
            pl = h.f(pa, 16 * i)
            nn = unit(mv(Li, pl[:3]))
            p0 = add(mv(L, [-pl[3] * x for x in pl[:3]]), t)       # a point on the old plane, moved
            _put(w, h, pa, 16 * i, nn + [-dot(nn, p0)])
        lo = [min(q[i] for q in pts) for i in range(3)]
        hi = [max(q[i] for q in pts) for i in range(3)]
        _put(w, h, ref, 32, [(b - a) / 2 for a, b in zip(lo, hi)] + [0.0])
        _put(w, h, ref, 48, [(b + a) / 2 for a, b in zip(lo, hi)] + [0.0])
        return r
    if cn == "hkpBoxShape":
        if norm(t) > 1e-4 or any(abs(L[i][j]) > 1e-4 for i in range(3) for j in range(3) if i != j):
            raise Skip("a box that the edit would shear or move off its centre")
        he = h.f(ref, 32)
        _put(w, h, ref, 32, [he[i] * abs(L[i][i]) for i in range(3)] + [he[3]])
        return h.f(ref, 16, 1)[0]
    if cn == "hkpSphereShape":
        s = abs(inv(L)[0][0]) and 1 / abs(inv(L)[0][0])
        if norm(t) > 1e-4 or any(abs(L[i][j] - s * (i == j)) > 1e-3 * s for i in range(3) for j in range(3)):
            raise Skip("a sphere that the edit would stretch or move")
        r = h.f(ref, 16, 1)[0] * s
        _put(w, h, ref, 16, [r])
        return r
    raise Skip(f"a {cn or 'missing'} shape")


# ---- meshes <-> bodies ----

def _segs(name):
    return [s.lower() for s in name.split("|") if len(s) >= 6]


def short(name):
    p = [s for s in name.split("|") if s]
    return p[0] if p else name


def match(bodies, meshes):
    """body ref -> mesh id. meshes: [(id, name, vertex count)]. Longest name segment the body name starts with."""
    out = {}
    for ref, name, shape in bodies:
        n = name.lower()
        best = None
        for mid, mname, nv in meshes:
            for s in _segs(mname):
                if n.startswith(s):
                    key = (len(s), "lod" not in mname.lower(), nv)
                    if best is None or key > best[0]:
                        best = (key, mid)
        if best:
            out[ref] = best[1]
    return out


def update(data, entries, meshes, fits, log=print):
    """Apply fits {mesh id: (M, t, how)} to the bodies of those meshes. meshes as in match(). Returns bodies changed."""
    fits = {k: v for k, v in fits.items() if not is_identity(v[0], v[1])}
    if not fits:
        return 0
    h = find(data, entries)
    if not h:
        log("collision: no Havok resource in this pack")
        return 0
    bodies = h.bodies()
    owner = match(bodies, meshes)
    names = {m[0]: m[1] for m in meshes}
    done = {}            # shape root -> mesh id
    written = set()      # file offsets already patched (shape nodes can be shared between roots)
    changed, skipped = 0, {}
    for ref, bname, shape in bodies:
        mid = owner.get(ref)
        if mid not in fits:
            continue
        M, t, how = fits[mid]
        if shape in done:
            if done[shape] is None or done[shape] != mid:
                skipped.setdefault(mid, "its shape is shared with another edited mesh" if done[shape] else
                                   skipped.get(mid, "skipped"))
                continue
        else:
            w = {}
            try:
                xform(h, shape, M, t, w)
            except Skip as ex:
                done[shape] = None
                skipped[mid] = f"it uses {ex}" if str(ex).startswith("a ") else str(ex)
                continue
            if written & set(w):
                done[shape] = None
                skipped[mid] = "part of its shape is shared with another edited object"
                continue
            written |= set(w)
            for a, b in w.items():
                data[a:a + len(b)] = b
            done[shape] = mid
            log(f"collision of {short(names[mid])}: "
                f"{len(w)} values, fit {how}")
        if h.objs.get(shape) == "hkpMoppBvTreeShape":          # point the body past the MOPP at its list
            ds, dst = h.child(shape, 52)
            struct.pack_into(">ii", data, h.gfix[(ref[0], ref[1] + 16)] + 4, ds, dst)
        orad = h.at(ref, 384)
        r = struct.unpack_from(">f", data, orad)[0]
        grow = max(norm(mv(M, e)) for e in ([1, 0, 0], [0, 1, 0], [0, 0, 1]))
        struct.pack_into(">f", data, orad, r * grow + norm(t))
        changed += 1
    for mid, why in skipped.items():
        log(f"collision of {short(names[mid])} left as it was: {why}")
    top = {_segs(names[m])[0] for m in owner.values() if _segs(names[m])}
    missing = sorted({short(names[m]) for m in fits if m not in owner.values()
                      and not (_segs(names[m]) and _segs(names[m])[0] in top)})   # LODs of a handled object are fine
    if missing:
        log(f"no rigid-body collision for: {', '.join(missing)} (fine for things you can drive through)")
    if changed:
        log(f"collision: updated {changed} rigid bodies")
    return changed


def main(argv):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import rpk_inspect as rpk
    if len(argv) < 2 or argv[1] != "--list":
        sys.exit(__doc__)
    data = bytearray(open(argv[0], "rb").read())
    _, entries = rpk.parse(bytes(data))
    h = find(data, entries)
    if not h:
        sys.exit("no Havok resource")
    flt = argv[2].lower() if len(argv) > 2 else ""

    def tree(ref, d=0):
        cn = h.objs.get(ref, "?")
        print("    " + "  " * d + cn.replace("hkp", "").replace("Shape", ""))
        for k in {"hkpMoppBvTreeShape": [52], "hkpConvexTransformShape": [24],
                  "hkpConvexTranslateShape": [24]}.get(cn, []):
            tree(h.ptr[(ref[0], ref[1] + k)], d + 1)
        if cn == "hkpListShape":
            arr = h.ptr[(ref[0], ref[1] + 24)]
            for i in range(h.i32(ref, 28)):
                tree(h.ptr[(arr[0], arr[1] + 16 * i)], d + 1)
    seen = set()
    for ref, name, shape in h.bodies():
        if flt in name.lower():
            print(name)
            if shape not in seen:
                seen.add(shape)
                tree(shape)


if __name__ == "__main__":
    main(sys.argv[1:])
