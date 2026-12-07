"""Edit a track's terrain (and water) collision: Havok triangle meshes under a MOPP.

    python tools/rpk_terrain.py <pack.rpk> --list
    python tools/rpk_terrain.py <pack.rpk> --check [--body NAME|all]
    python tools/rpk_terrain.py <pack.rpk> --bump X Z RADIUS HEIGHT --out OUT.rpk [options]
    python tools/rpk_terrain.py <pack.rpk> --ridge X0 X1 Z HALF HEIGHT --out OUT.rpk [options]
    python tools/rpk_terrain.py <pack.rpk> --heightmap MAP.png X0 Z0 X1 Z1 HEIGHT --out OUT.rpk [--fade M]
    python tools/rpk_terrain.py <orig.rpk> --from-render <edited.rpk> --out OUT.rpk [options]

    options: --body NAME (default GRAND_WORLD_MOPP; water bodies are water*), --mopp auto|widen|rebuild,
             --no-render

Terrain is one rigid body (GRAND_WORLD_MOPP on Kanaloa Bay): an hkpMoppBvTreeShape over an
hkpStorageExtendedMeshShape whose triangle subparts hold world-space vertices (vec4, big-endian)
and u16 index rows. Water bodies (water*) have the same layout with u32 indices.

Moving vertices is easy; the catch is the MOPP code, Havok's compiled bounding-volume tree, which
the game walks to find the triangles near a query. A triangle moved outside the boxes the MOPP
encodes for it is never found, so the car falls through it. Two ways to fix it:

    widen    keep the code and, for every edited triangle, follow its path through the tree and move
             each split plane or clip bound just far enough to contain it. Small edits only: the
             tree's 8-bit node coordinates limit how far a bound can move.
    rebuild  compile a new MOPP for the whole body (median splits, 512-byte chunks, same quantisation
             origin and scale) and write it over the old code, padded to the same length. Kanaloa
             Bay's terrain gives 1.0 MB in place of 1.6 MB; every water body fits too.
    auto     widen, and rebuild if widening can't contain the edit (the default).

    --bump      raise (or with a negative HEIGHT, lower) the ground around X,Z with a cosine falloff
    --ridge     a bank across the ground: full HEIGHT from X0 to X1 (10 m taper each end), cosine
                profile along z, HALF metres either side of Z
    --heightmap a grayscale image laid over the rectangle X0..X1, Z0..Z1 (column 0 at X0, row 0 at Z0):
                mid-grey keeps the ground, white raises it by HEIGHT, black lowers it by HEIGHT, faded
                to 0 over --fade metres (default 10) inside the edges. Only existing vertices move, so
                detail finer than the mesh (about 4-10 m between vertices on Kanaloa Bay) is lost.
    --from-render   take the terrain render meshes from an edited pack (rpk_mesh --import output),
                    and move the collision vertices that sit on moved render vertices by the same amount
    --check     walk the MOPP and confirm every triangle of the body is reachable

Also updates the shape's AABB and the body's objectRadius. With --bump, --ridge and --heightmap the render meshes
move too (unless --no-render): vertex buffers drawing the collision mesh, and the vertices of ground
layers lying within 1 m of it (a layer is skipped when under 90% of its vertices in the edit area lie
on the old ground); their mesh bounds are recomputed so the game doesn't cull them. Every edit is
checked by reloading the result and walking the new MOPP; the pack is not written if any triangle
that was reachable before is unreachable after.
"""

import argparse, math, os, struct, sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpk_inspect, rpk_havok  # noqa: E402

DIRS = {0x10: (1, 0, 0), 0x11: (0, 1, 0), 0x12: (0, 0, 1), 0x13: (0, 1, 1), 0x14: (0, 1, -1),
        0x15: (1, 0, 1), 0x16: (1, 0, -1), 0x17: (1, 1, 0), 0x18: (1, -1, 0), 0x19: (1, 1, 1),
        0x1A: (1, 1, -1), 0x1B: (1, -1, 1), 0x1C: (1, -1, -1)}


RESCALE_MIN = 3   # rescale a node only when it gains this many bits (smaller code, see rebuild)


class Refuse(Exception):
    pass


# ---------------------------------------------------------------- loading

class Body:
    """One MOPP + extended-mesh rigid body: its triangles, where they live in the file, and the MOPP."""

    def __init__(self, data, h, ref, name, shp):
        self.d, self.h, self.ref, self.name, self.shp = data, h, ref, name, shp
        P = self.P
        if h.objs.get(shp) != "hkpMoppBvTreeShape":
            raise Refuse(f"{name}: shape is {h.objs.get(shp)}, not a MOPP")
        self.em = P(shp, 52)
        if h.objs.get(self.em) not in ("hkpStorageExtendedMeshShape", "hkpExtendedMeshShape"):
            raise Refuse(f"{name}: MOPP child is {h.objs.get(self.em)}")
        self.code = P(shp, 16)
        info = h.f(self.code, 16)
        self.O, self.SC = np.array(info[:3]), info[3]
        self.mat = h.at(P(self.code, 32))
        self.mlen = h.i32(self.code, 36)
        self.m = data[self.mat:self.mat + self.mlen]          # a view: patches go straight into the pack
        em = self.em
        tsp, nt = P(em, 80), h.i32(em, 84)
        ms = P(em, 192)
        self.subs = []
        for i in range(nt):
            s = (tsp[0], tsp[1] + 64 * i)
            st = P(ms, 4 * i)
            vref, nv = P(st, 8), h.i32(st, 12)
            iref, ni, isz = P(st, 20), h.i32(st, 24), 2           # u16 indices (terrain)
            if ni == 0:
                iref, ni, isz = P(st, 32), h.i32(st, 36), 4       # u32 indices (water)
            if h.i32(s, 24) != 16 or ni != 4 * h.i32(s, 16) or iref is None:
                raise Refuse(f"{name}: subpart {i} isn't vec4 vertices with 4-entry index rows")
            vat, iat = h.at(vref), h.at(iref)
            V = np.frombuffer(bytes(data[vat:vat + 16 * nv]), ">f4").reshape(-1, 4)[:, :3].astype(np.float64)
            I = np.frombuffer(bytes(data[iat:iat + isz * ni]), ">u2" if isz == 2 else ">u4")
            I = I.reshape(-1, 4)[:, :3].astype(np.int64)
            self.subs.append(dict(i=i, ref=s, V=V, I=I, vat=vat, toff=h.i32(s, 60)))
        # welding info: hkArray<u16> per subpart at +32? (weldingInfo pointer lives in the storage, see doc)
        self.keys = np.concatenate([(s["i"] << 20) | np.arange(len(s["I"])) for s in self.subs])
        self.kidx = {int(k): j for j, k in enumerate(self.keys)}

    def P(self, r, k):
        return self.h.ptr.get((r[0], r[1] + k))

    def tri_boxes(self, subs=None):
        lo, hi = [], []
        for s in subs or self.subs:
            T = s["V"][s["I"]]
            lo.append(T.min(1))
            hi.append(T.max(1))
        return np.concatenate(lo), np.concatenate(hi)

    def quant(self, lo, hi):
        return (np.floor((lo - self.O) * self.SC).astype(np.int64),
                np.ceil((hi - self.O) * self.SC).astype(np.int64))

    # ------------------------------------------------------------ MOPP virtual machine

    @staticmethod
    def _proj(mn, mx, off, s, dr):
        """The node's 8-bit-ish projection of integer boxes (mn, mx: n x 3) on direction dr."""
        lo = np.zeros(len(mn), np.int64)
        hi = np.zeros(len(mn), np.int64)
        for a in range(3):
            if dr[a] > 0:
                lo += mn[:, a] - off[a]
                hi += mx[:, a] - off[a]
            elif dr[a] < 0:
                lo -= mx[:, a] - off[a]
                hi -= mn[:, a] - off[a]
        n = sum(abs(x) for x in dr)
        neg = sum(1 for x in dr if x < 0) * (256 << s)
        lo, hi = lo + neg, hi + neg
        if n == 1:
            return lo >> s, hi >> s
        if n == 2:
            return lo >> (s + 1), hi >> (s + 1)
        return (lo // 3) >> s, (hi // 3) >> s

    def walk(self, mn, mx, keys=None, record=None):
        """Run the MOPP with every box in (mn, mx) as its own query.

        Returns (found, missed): found[j] is True when box j reached the terminal of keys[j].
        record: a set of row indices whose path (list of nodes) is collected in self.paths."""
        m, keys = self.m, self.keys if keys is None else keys
        want = {int(k): j for j, k in enumerate(keys)}
        found = np.zeros(len(keys), bool)
        self.paths = {}
        rec = record or set()
        st = [(0, np.arange(len(keys)), (0, 0, 0), 16, 0, ())]
        while st:
            i, idx, off, s, toff, path = st.pop()
            while len(idx):
                c = m[i]
                a = m[i + 1:i + 8]
                node = (i, c, off, s)
                if c in (1, 2, 3, 4):
                    off = tuple(off[k] + (a[k] << s) for k in range(3))
                    s -= c
                    i += 4
                elif c == 5:
                    i += 2 + a[0]
                elif c == 6:
                    i += 3 + (a[0] << 8 | a[1])
                elif c == 9:
                    toff += a[0]
                    i += 2
                elif c == 0xA:
                    toff += a[0] << 8 | a[1]
                    i += 3
                elif c == 0xB:
                    toff = int.from_bytes(a[:4], "big")
                    i += 5
                elif c == 0xC:
                    i = (a[0] << 8 | a[1]) * 512
                elif 0x10 <= c <= 0x1C or 0x23 <= c <= 0x25:
                    dr = DIRS[c] if c <= 0x1C else DIRS[c - 0x13]
                    lo, hi = self._proj(mn[idx], mx[idx], off, s, dr)
                    if c <= 0x1C:
                        jr, nl = i + 4 + a[2], i + 4
                    else:
                        jr, nl = i + 7 + (a[4] << 8 | a[5]), i + 7 + (a[2] << 8 | a[3])
                    st.append((jr, idx[hi >= a[1]], off, s, toff, path + ((node, "R"),) if rec else ()))
                    idx = idx[lo <= a[0]]
                    path = path + ((node, "L"),) if rec else ()
                    i = nl
                elif 0x20 <= c <= 0x22:
                    lo, hi = self._proj(mn[idx], mx[idx], off, s, DIRS[c - 0x10])
                    st.append((i + 3 + a[1], idx[hi >= a[0]], off, s, toff, path + ((node, "R"),) if rec else ()))
                    idx = idx[lo <= a[0]]
                    path = path + ((node, "L"),) if rec else ()
                    i += 3
                elif 0x26 <= c <= 0x28 or 0x29 <= c <= 0x2B:
                    if c <= 0x28:
                        lo, hi = self._proj(mn[idx], mx[idx], off, s, DIRS[c - 0x16])
                        idx = idx[(hi >= a[0]) & (lo <= a[1])]
                        i += 3
                    else:
                        ax = c - 0x29
                        A, B = int.from_bytes(a[0:3], "big"), int.from_bytes(a[3:6], "big")
                        idx = idx[(mx[idx, ax] >= A) & (mn[idx, ax] <= B)]
                        i += 7
                    path = path + ((node, "C"),) if rec else ()
                elif 0x30 <= c <= 0x53:
                    v = c - 0x30 if c < 0x50 else int.from_bytes(a[:c - 0x4F], "big")
                    j = want.get(toff + v)
                    if j is not None and j in set(idx.tolist()):
                        found[j] = True
                        if j in rec:
                            self.paths.setdefault(j, []).append(path)
                    break
                else:
                    raise Refuse(f"{self.name}: unknown MOPP opcode {c:#x} at {i}")
        return found

    # ------------------------------------------------------------ widening

    @staticmethod
    def _vproj(Tq, off, s, dr):
        """Projection of a triangle's vertices (MOPP units, 3 x 3 floats) at a node: the tight (lo, hi)."""
        dr = np.array(dr)
        n = int(abs(dr).sum())
        p = (Tq - np.array(off, float)) @ dr + int((dr < 0).sum()) * (256 << s)
        return int(np.floor(p.min() / (n << s))), int(np.floor(p.max() / (n << s)))

    def contained(self, path, Tq, mn, mx):
        """Nodes on the path that don't contain the triangle (the MOPP builder's invariant)."""
        m, out = self.m, []
        for (i, c, off, s), side in path:
            if 0x10 <= c <= 0x25:
                dr = DIRS[c] if c <= 0x1C else (DIRS[c - 0x13] if c >= 0x23 else DIRS[c - 0x10])
                lo, hi = self._vproj(Tq, off, s, dr)
                single = 0x20 <= c <= 0x22
                if side == "L" and hi > m[i + 1]:
                    out.append((i, c, "L", lo, hi))
                if side == "R" and lo < m[i + (1 if single else 2)]:
                    out.append((i, c, "R", lo, hi))
            elif 0x26 <= c <= 0x28:
                lo, hi = self._vproj(Tq, off, s, DIRS[c - 0x16])
                if lo < m[i + 1] or hi > m[i + 2]:
                    out.append((i, c, "C", lo, hi))
            elif 0x29 <= c <= 0x2B:
                ax = c - 0x29
                if mn[ax] < int.from_bytes(m[i + 1:i + 4], "big") or mx[ax] > int.from_bytes(m[i + 4:i + 7], "big"):
                    out.append((i, c, "C", mn[ax], mx[ax]))
        return out

    def widen(self, rows, Tq_new, log=print):
        """Patch the MOPP so every node on each row's path contains the row's new triangle.

        A MOPP node sends a query left when its projection's low end is <= the left plane, so a
        triangle in the left subtree must lie entirely at or below it (and the mirror for right,
        and inside both planes for a clip). The original code keeps that invariant (checked: every
        triangle, projected through its three vertices); this restores it for moved triangles by
        pushing planes outwards. rows: indices into self.keys; Tq_new: their new vertices, MOPP units."""
        mn_old, mx_old = self.quant(*self.tri_boxes())
        found = self.walk(mn_old[rows], mx_old[rows], self.keys[rows], record=set(range(len(rows))))
        if not found.all():
            raise Refuse(f"{self.name}: {int((~found).sum())} edited triangles aren't reachable in the original MOPP")
        m, changed, bad = self.m, set(), []
        backup = bytes(m)
        for j in range(len(rows)):
            mn_j = np.floor(Tq_new[j].min(0)).astype(np.int64)
            mx_j = np.ceil(Tq_new[j].max(0)).astype(np.int64)
            for path in self.paths[j]:
                for i, c, side, lo, hi in self.contained(path, Tq_new[j], mn_j, mx_j):
                    if 0x10 <= c <= 0x25 and 0x20 <= c <= 0x22:
                        bad.append((j, i, c, "single threshold"))
                    elif side == "L":
                        if hi > 255:
                            bad.append((j, i, c, "left", hi))
                        else:
                            m[i + 1] = min(255, hi + 1)
                    elif side == "R":
                        if lo < 0:
                            bad.append((j, i, c, "right", lo))
                        else:
                            m[i + 2] = max(0, lo - 1)
                    elif c <= 0x28:
                        if lo < 0 or hi > 255:
                            m[i:i + 3] = bytes((5, 1, 0))   # past the node's range: skip the clip (jump 3)
                        else:
                            m[i + 1] = max(0, min(m[i + 1], lo - 1))
                            m[i + 2] = min(255, max(m[i + 2], hi + 1))
                    else:
                        A, B = int.from_bytes(m[i + 1:i + 4], "big"), int.from_bytes(m[i + 4:i + 7], "big")
                        m[i + 1:i + 4] = int(max(0, min(A, lo - 1))).to_bytes(3, "big")
                        m[i + 4:i + 7] = int(min(0xFFFFFF, max(B, hi + 1))).to_bytes(3, "big")
                    changed.add(i)
        self.bad = bad
        if bad:
            m[:] = backup
            raise Refuse(f"{self.name}: the edit moves {len({x[0] for x in bad})} triangles too far for "
                         f"{len({x[1] for x in bad})} MOPP nodes (8-bit node range); make it smaller or smoother")
        # every moved triangle must now be contained along its whole path
        for j in range(len(rows)):
            mn_j = np.floor(Tq_new[j].min(0)).astype(np.int64)
            mx_j = np.ceil(Tq_new[j].max(0)).astype(np.int64)
            for path in self.paths[j]:
                left = self.contained(path, Tq_new[j], mn_j, mx_j)
                assert not left, left
        log(f"  {self.name}: widened {len(changed)} MOPP nodes for {len(rows)} moved triangles")
        return changed

    # ------------------------------------------------------------ rebuilding

    def rebuild(self, mn, mx, log=print):
        """Compile a new MOPP for all triangles (integer boxes mn, mx in MOPP units, rows as self.keys)
        and write it over the old code, which keeps its size (the rest is 0xCD padding, as Havok pads).

        Uses only node types the original tree uses: x/y/z splits (0x10-0x12, 0x23-0x25 when the left
        side is longer than 255 bytes), rescales (0x01-0x04), triangle-offset bases (0x0B), terminals
        (0x30-0x53) and chunk jumps (0x0C). The code is laid out in 512-byte chunks like the original
        (the PS3 walks it chunk by chunk): jumps stay inside a chunk, and subtrees that don't fit are cut
        off into chunks of their own. Split planes sit one unit outside the triangles they hold."""
        sys.setrecursionlimit(20000)
        keys = self.keys.astype(np.int64)
        CAP = 512

        class N:
            __slots__ = ("k", "a", "kids", "cut", "res")

            def __init__(self, k, a, kids=()):
                self.k, self.a, self.kids, self.cut, self.res = k, a, list(kids), False, 0

        def build(idx, off, s, t):
            ks = keys[idx]
            kmin, kmax = int(ks.min()), int(ks.max())
            if not (t is not None and t <= kmin and kmax - t < 256) and kmax - kmin < 256:
                return N("b", kmin, [build(idx, off, s, kmin)])
            plo = (mn[idx] - off) >> s
            phi = (mx[idx] - off) >> s
            if s > 0 and len(idx) > 1:
                a = plo.min(0)
                span = int((phi.max(0) - a).max())
                c = 0
                while c < min(4, s) and (span + 1) << (c + 1) <= 256:
                    c += 1
                if c >= RESCALE_MIN or (c >= 1 and c == s):
                    return N("r", (c, a), [build(idx, off + (a << s), s - c, t)])
            if len(idx) == 1:
                return N("t", kmin - (t or 0))
            cen = plo + phi
            ax = int(np.argmax(cen.max(0) - cen.min(0)))
            order = np.argsort(cen[:, ax], kind="stable")
            h = len(idx) // 2
            L, R = order[:h], order[h:]
            A = min(255, int(phi[L, ax].max()) + 1)
            B = max(0, int(plo[R, ax].min()) - 1)
            return N("s", (ax, A, B), [build(idx[L], off, s, t), build(idx[R], off, s, t)])

        def term(v):
            if v < 32:
                return bytes((0x30 + v,))
            for n in range(1, 5):
                if v < 1 << (8 * n):
                    return bytes((0x4F + n,)) + v.to_bytes(n, "big")
            raise Refuse(f"{self.name}: triangle key {v:#x} too large")

        def own(n):
            """Bytes this node adds in front of its children."""
            if n.k == "t":
                return term(n.a)
            if n.k == "b":
                return bytes((0x0B,)) + n.a.to_bytes(4, "big")
            if n.k == "r":
                return bytes((n.a[0],)) + bytes(int(x) for x in n.a[1])
            return None

        def res(n):
            """Size of n in its chunk, cutting children into their own chunks until it fits."""
            if n.k == "t":
                n.res = len(own(n))
                return n.res
            r = [res(c) for c in n.kids]
            while True:
                rr = [3 if c.cut else x for c, x in zip(n.kids, r)]
                if n.k == "s":
                    tot = (4 if rr[0] <= 255 else 7) + sum(rr)
                else:
                    tot = len(own(n)) + rr[0]
                if tot <= CAP:
                    n.res = tot
                    return tot
                big = max((x, i) for i, (c, x) in enumerate(zip(n.kids, r)) if not c.cut)[1]
                n.kids[big].cut = True

        root = build(np.arange(len(keys)), np.zeros(3, np.int64), 16, 0)
        res(root)
        chunks, queue = [], [root]
        index = {id(root): 0}

        def ser(n, top):
            if n.cut and not top:
                if id(n) not in index:
                    index[id(n)] = len(index)
                    queue.append(n)
                k = index[id(n)]
                return bytes((0x0C, k >> 8, k & 255))
            if n.k == "s":
                ax, A, B = n.a
                lb, rb = ser(n.kids[0], False), ser(n.kids[1], False)
                if len(lb) <= 255:
                    return bytes((0x10 + ax, A, B, len(lb))) + lb + rb
                return bytes((0x23 + ax, A, B, 0, 0)) + len(lb).to_bytes(2, "big") + lb + rb
            return own(n) + (ser(n.kids[0], False) if n.kids else b"")

        while len(chunks) < len(queue):
            b = ser(queue[len(chunks)], True)
            assert len(b) <= CAP
            chunks.append(b + b"\xcd" * (CAP - len(b)))
        code = b"".join(chunks)
        if len(chunks) > 0xFFFF or len(code) > self.mlen:
            raise Refuse(f"{self.name}: the rebuilt MOPP needs {len(code)} bytes, the old one has {self.mlen}")
        self.m[:] = code + b"\xcd" * (self.mlen - len(code))
        self.d[self.mat:self.mat + self.mlen] = self.m
        log(f"  {self.name}: rebuilt the MOPP ({len(code)} of {self.mlen} bytes, {len(chunks)} chunks)")

    # ------------------------------------------------------------ editing

    def set_vertices(self, newV, log=print, mode="auto"):
        """newV: list of n x 3 arrays, one per subpart. Writes the vertices, fixes the MOPP and the bounds.
        mode: "widen" patches the old MOPP in place, "rebuild" compiles a new one, "auto" widens and
        falls back to a rebuild when the edit is too large for the old tree."""
        moved_tri = []
        for s, V in zip(self.subs, newV):
            ch = np.nonzero(np.any(np.abs(V - s["V"]) > 0, axis=1))[0]
            if len(ch):
                t = np.nonzero(np.isin(s["I"], ch).any(axis=1))[0]
                moved_tri.append((s["i"] << 20) | t)
        if not moved_tri:
            log(f"  {self.name}: nothing moved")
            return 0
        keys = np.concatenate(moved_tri)
        rows = np.array([self.kidx[int(k)] for k in keys])
        # new boxes
        lo = []
        for k in keys:
            s = self.subs[int(k) >> 20]
            lo.append((newV[s["i"]][s["I"][int(k) & 0xFFFFF]] - self.O) * self.SC)
        Tq = np.array(lo)
        Vall = np.concatenate(newV)
        if (Vall.min(0) < self.O).any() or ((Vall.max(0) - self.O) * self.SC >= 1 << 24).any():
            raise Refuse(f"{self.name}: the edit leaves the MOPP's coordinate range")
        need_rebuild = mode == "rebuild"
        if mode != "rebuild":
            try:
                self.widen(rows, Tq, log)
                self.d[self.mat:self.mat + self.mlen] = self.m      # self.m is a copy of the code
            except Refuse as e:
                if mode == "widen":
                    raise
                log(f"  {e}; rebuilding the MOPP instead")
                need_rebuild = True
        for s, V in zip(self.subs, newV):
            out = np.frombuffer(bytes(self.d[s["vat"]:s["vat"] + 16 * len(V)]), ">f4").reshape(-1, 4).copy()
            out[:, :3] = V
            self.d[s["vat"]:s["vat"] + 16 * len(V)] = out.astype(">f4").tobytes()
            s["V"] = V
        if need_rebuild:
            self.rebuild(*self.quant(*self.tri_boxes()), log=log)
        # shape AABB (half extents +48, centre +64; the 4th float is kept)
        cmin, cmax = Vall.min(0), Vall.max(0)
        hx = self.h.f(self.em, 48)
        cx = self.h.f(self.em, 64)
        old_lo = np.array(cx[:3]) - np.array(hx[:3])
        old_hi = np.array(cx[:3]) + np.array(hx[:3])
        lo2, hi2 = np.minimum(old_lo, cmin), np.maximum(old_hi, cmax)
        at = self.h.at(self.em, 48)
        struct.pack_into(">3f", self.d, at, *((hi2 - lo2) / 2))
        struct.pack_into(">3f", self.d, at + 16, *((hi2 + lo2) / 2))
        # objectRadius of the body grows with the farthest vertex from its origin
        r = float(np.sqrt((Vall ** 2).sum(1)).max())
        if r > self.h.f(self.ref, 384, 1)[0]:
            struct.pack_into(">f", self.d, self.h.at(self.ref, 384), r)
        log(f"  {self.name}: moved {len(rows)} triangles")
        return len(rows)

    def check(self):
        mn, mx = self.quant(*self.tri_boxes())
        found = self.walk(mn, mx)
        return int(found.sum()), len(found)


def load(data, want=None, skipped=None):
    """Mesh bodies of the pack whose name contains `want`. Bodies in a layout this tool can't edit
    are left out, with the reason appended to `skipped` when it's given."""
    _, entries = rpk_inspect.parse(bytes(data))
    h = rpk_havok.find(data, entries)
    if not h:
        raise Refuse("no Havok collision in this pack")
    out = []
    for ref, name, shp in h.bodies():
        if shp is None or h.objs.get(shp) != "hkpMoppBvTreeShape":
            continue
        em = h.ptr.get((shp[0], shp[1] + 52))
        if h.objs.get(em) not in ("hkpStorageExtendedMeshShape", "hkpExtendedMeshShape"):
            continue
        if want and want.lower() not in name.lower():
            continue
        try:
            out.append(Body(data, h, ref, name, shp))
        except Refuse as e:
            if skipped is not None:
                skipped.append(str(e))
    return out, entries


# ---------------------------------------------------------------- displacement helpers

def _smooth(t):
    """0 at t <= 0, 1 at t >= 1, cosine in between."""
    t = np.clip(t, 0.0, 1.0)
    return 0.5 - 0.5 * np.cos(np.pi * t)


def cosine_bump(x0, z0, radius, height):
    """A round hill (or dip, height < 0) centred on x0, z0."""
    def f(x, z):
        r = np.hypot(x - x0, z - z0) / radius
        return np.where(r < 1, height * 0.5 * (1 + np.cos(np.pi * np.minimum(r, 1))), 0.0)
    return f


def ridge(x0, x1, z0, half, height, taper=10.0):
    """A bank across the ground: full height for x0 <= x <= x1 (fading out over `taper` metres on
    each side), a cosine profile along z centred on z0 with half-length `half`."""
    def f(x, z):
        wx = _smooth((x - (x0 - taper)) / taper) * _smooth(((x1 + taper) - x) / taper)
        r = np.abs(z - z0) / half
        return height * wx * np.where(r < 1, 0.5 * (1 + np.cos(np.pi * np.minimum(r, 1))), 0.0)
    return f


def heightmap(path, x0, z0, x1, z1, height, fade=10.0):
    """Offsets from a grayscale image (8- or 16-bit PNG, or anything PIL reads) laid over the world
    rectangle x0..x1, z0..z1: column 0 sits at x0, row 0 at z0. Mid-grey (0.5) leaves the ground as it
    is, white raises it by `height`, black lowers it by `height`. Sampled bilinearly at each vertex; the
    offset fades to 0 over `fade` metres inside the rectangle's edges, so nothing steps at its border."""
    from PIL import Image
    im = Image.open(path)
    if im.mode in ("I;16", "I;16B", "I;16L", "I"):
        a = np.asarray(im, np.float64)
        a = a / (65535.0 if a.max() > 255 else 255.0)
    else:
        a = np.asarray(im.convert("L"), np.float64) / 255.0
    rows, cols = a.shape
    if rows < 2 or cols < 2:
        raise Refuse(f"{path}: the heightmap needs at least 2 x 2 pixels")
    off = (a - 0.5) * 2.0 * height

    def f(x, z):
        u = (np.asarray(x, np.float64) - x0) / (x1 - x0) * (cols - 1)
        v = (np.asarray(z, np.float64) - z0) / (z1 - z0) * (rows - 1)
        inside = (u >= 0) & (u <= cols - 1) & (v >= 0) & (v <= rows - 1)
        uc, vc = np.clip(u, 0, cols - 1), np.clip(v, 0, rows - 1)
        i0, j0 = np.minimum(vc.astype(np.int64), rows - 2), np.minimum(uc.astype(np.int64), cols - 2)
        fu, fv = uc - j0, vc - i0
        h = (off[i0, j0] * (1 - fu) * (1 - fv) + off[i0, j0 + 1] * fu * (1 - fv)
             + off[i0 + 1, j0] * (1 - fu) * fv + off[i0 + 1, j0 + 1] * fu * fv)
        if fade > 0:
            ex = np.minimum(np.abs(x - x0), np.abs(x1 - x)) / fade
            ez = np.minimum(np.abs(z - z0), np.abs(z1 - z)) / fade
            h = h * _smooth(ex) * _smooth(ez)
        return np.where(inside, h, 0.0)
    return f


def apply(body, f, log=print, mode="auto"):
    """Raise every vertex of the body by f(x, z)."""
    newV = []
    for s in body.subs:
        V = s["V"].copy()
        V[:, 1] += f(V[:, 0], V[:, 2])
        newV.append(V)
    return body.set_vertices(newV, log, mode)


# ---------------------------------------------------------------- render meshes

POS_TYPES = {0x09: (12, ">f4"), 0x05: (6, ">f2")}


def _poskey(P):
    q = np.round(np.asarray(P, np.float64) * 100).astype(np.int64) + (1 << 20)   # 1 cm grid
    return (q[:, 0] << 42) | (q[:, 1] << 21) | q[:, 2]


def _pack(data):
    import rpk_mesh
    p = rpk_mesh.Pack.__new__(rpk_mesh.Pack)
    p.path = None
    p.load(data)
    return p


def _positions(pack, vid):
    """(n x 3 float array, writer) for a vertex buffer, or None if its positions aren't float/half."""
    try:
        vb = pack.vb(vid)
    except (ValueError, KeyError):
        return None
    a = vb.attr(1)
    if not a or a[0] not in POS_TYPES:
        return None
    size, dt = POS_TYPES[a[0]]
    raw = np.frombuffer(bytes(pack.data[vb.base:vb.base + vb.count * vb.stride]), np.uint8)
    raw = raw.reshape(vb.count, vb.stride)
    P = np.ascontiguousarray(raw[:, a[1]:a[1] + size]).view(dt).reshape(-1, 3).astype(np.float64)

    def write(newP):
        r = raw.copy()
        r[:, a[1]:a[1] + size] = np.ascontiguousarray(np.asarray(newP).astype(dt)).view(np.uint8).reshape(len(r), size)
        pack.data[vb.base:vb.base + vb.count * vb.stride] = r.tobytes()
    return P, write


def terrain_buffers(pack, collision_pts, share=0.3):
    """Vertex buffers that draw the collision mesh: more than `share` of their positions sit on
    collision vertices (to 1 cm). {vb id: (positions, writer)}"""
    ck = np.unique(_poskey(collision_pts))
    out = {}
    for e in pack.entries:
        if e["type"] != 0x03:
            continue
        r = _positions(pack, e["id"])
        if r is None or not len(r[0]):
            continue
        if np.isin(_poskey(r[0]), ck).mean() > share:
            out[e["id"]] = r
    return out


def _rebound(pack, vids, log):
    import rpk_mesh
    n = 0
    for e in pack.meshes():
        if set(pack.mesh(e)[1]) & set(vids):
            n += bool(rpk_mesh.update_bounds(pack, e))
    log(f"  updated the bounds of {n} render meshes")


def _ground(tris, P):
    """Collision ground height under each point (x, z) of P, NaN where no triangle covers it.
    tris: (n, 3, 3) world-space triangles."""
    out = np.full(len(P), np.nan)
    if not len(P):
        return out
    lo, hi = P[:, [0, 2]].min(0) - 1, P[:, [0, 2]].max(0) + 1
    tmn, tmx = tris[:, :, [0, 2]].min(1), tris[:, :, [0, 2]].max(1)
    tris = tris[np.all(tmx >= lo, 1) & np.all(tmn <= hi, 1)]
    q0 = P[:, [0, 2]]
    for t in tris:
        a = t[0, [0, 2]]
        v0, v1 = t[1, [0, 2]] - a, t[2, [0, 2]] - a
        d = v0[0] * v1[1] - v0[1] * v1[0]
        if abs(d) < 1e-9:
            continue
        q = q0 - a
        u = (q[:, 0] * v1[1] - q[:, 1] * v1[0]) / d
        v = (v0[0] * q[:, 1] - v0[1] * q[:, 0]) / d
        m = (u >= -1e-4) & (v >= -1e-4) & (u + v <= 1 + 1e-4)
        out[m] = t[0, 1] + u[m] * (t[1, 1] - t[0, 1]) + v[m] * (t[2, 1] - t[0, 1])
    return out


def render_displace(data, f, collision_tris, log=print, share=0.3, hug=1.0):
    """Move the terrain render meshes by the same f(x, z) as the collision. Returns the new pack bytes.

    Two kinds of vertex buffer move: those drawing the collision mesh itself (more than `share` of
    their positions on collision vertices), and ground layers that follow it (every vertex the edit
    touches lies within `hug` metres of the old collision surface: blend and detail layers, decals).
    Anything standing on the ground (rocks, trees, props) is left alone."""
    pack = _pack(data)
    tris = np.asarray(collision_tris, np.float64)
    pts = tris.reshape(-1, 3)
    bufs = terrain_buffers(pack, pts, share)
    lo = pts[:, [0, 2]].min(0)
    moved, layers = 0, []
    for e in pack.entries:
        if e["type"] != 0x03:
            continue
        r = bufs.get(e["id"]) or _positions(pack, e["id"])
        if r is None or not len(r[0]):
            continue
        P, write = r
        dy = f(P[:, 0], P[:, 2])
        hit = dy != 0
        if not hit.any():
            continue
        if e["id"] not in bufs:
            # a ground layer: move the vertices lying on the old surface, leave anything else
            g = _ground(tris, P[hit])
            on = ~np.isnan(g)
            on[on] = np.abs(P[hit][on, 1] - g[on]) <= hug
            if on.sum() < 0.9 * hit.sum():
                continue
            idx = np.flatnonzero(hit)
            dy = dy.copy()
            dy[idx[~on]] = 0
            hit = dy != 0
            layers.append(e["id"])
        P = P.copy()
        P[:, 1] += dy
        write(P)
        moved += int(hit.sum())
    pack._vbs = {}
    log(f"  render: {len(bufs)} terrain vertex buffers and {len(layers)} ground layers, {moved} vertices moved")
    _rebound(pack, list(bufs) + layers, log)
    return pack.data


def from_render(orig, edited, body, log=print, mode="auto"):
    """Move the body's collision vertices the way an rpk_mesh --import moved the terrain render
    vertices. Vertex buffers are matched by id; vertices the import appended (new faces) have no
    collision counterpart and are ignored."""
    po, pe = _pack(orig), _pack(edited)
    Vc = np.concatenate([s["V"] for s in body.subs])
    bufs = terrain_buffers(po, Vc)
    src, dst = [], []
    for vid, (P, _) in bufs.items():
        r = _positions(pe, vid)
        if r is None:
            continue
        Q = r[0][:len(P)]
        ch = np.any(np.abs(Q - P) > 1e-4, axis=1)
        src.append(P[ch])
        dst.append(Q[ch])
    if not src or not sum(len(s) for s in src):
        log("  no terrain render vertices moved")
        return 0
    src, dst = np.concatenate(src), np.concatenate(dst)
    k, first = np.unique(_poskey(src), return_index=True)
    dst = dst[first]
    newV, hit = [], 0
    for s in body.subs:
        V = s["V"].copy()
        kv = _poskey(V)
        j = np.searchsorted(k, kv)
        j[j == len(k)] = 0
        m = k[j] == kv
        V[m] = dst[j[m]]
        hit += int(m.sum())
        newV.append(V)
    log(f"  {len(k)} render vertices moved, {hit} collision vertices follow them")
    return body.set_vertices(newV, log, mode)


# ---------------------------------------------------------------- command line

def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("rpk")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--body", default="GRAND_WORLD_MOPP")
    ap.add_argument("--bump", nargs=4, type=float, metavar=("X", "Z", "RADIUS", "HEIGHT"))
    ap.add_argument("--ridge", nargs=5, type=float, metavar=("X0", "X1", "Z", "HALF", "HEIGHT"))
    ap.add_argument("--heightmap", nargs=6, metavar=("PNG", "X0", "Z0", "X1", "Z1", "HEIGHT"),
                    help="offsets from a grayscale image over the rectangle: mid-grey 0, white +HEIGHT, "
                         "black -HEIGHT; column 0 at X0, row 0 at Z0")
    ap.add_argument("--fade", type=float, default=10.0, help="--heightmap: metres faded out inside the edges")
    ap.add_argument("--from-render", metavar="EDITED.rpk")
    ap.add_argument("--mopp", choices=("auto", "widen", "rebuild"), default="auto")
    ap.add_argument("--no-render", action="store_true")
    ap.add_argument("--out")
    a = ap.parse_args(argv)
    data = bytearray(open(a.rpk, "rb").read())
    skipped = []
    if a.list or a.check:
        want = None if a.list or a.body == "all" else a.body
        bodies, _ = load(data, want, skipped)
        for b in bodies:
            n = sum(len(s["I"]) for s in b.subs)
            line = f"{b.name:28s} {len(b.subs):3d} subparts {n:6d} triangles  MOPP {b.mlen} bytes"
            if a.check:
                ok, n = b.check()
                line += f"  {ok}/{n} reachable" + ("" if ok == n else "  MISSING")
            print(line)
        for s in skipped:
            print("skipped:", s)
        return
    bodies, _ = load(data, a.body, skipped)
    before = {x.name: x.check()[0] for x in bodies}
    exact = [x for x in bodies if x.name.lower() == a.body.lower()]
    b = (exact or bodies or [None])[0]
    if b is None:
        raise Refuse(f"no editable mesh body named {a.body} " + str(skipped))
    f = cosine_bump(*a.bump) if a.bump else ridge(*a.ridge) if a.ridge else None
    if a.heightmap:
        f = heightmap(a.heightmap[0], *(float(v) for v in a.heightmap[1:]), fade=a.fade)
    if a.from_render:
        orig = bytes(data)
        data = bytearray(open(a.from_render, "rb").read())
        b = [x for x in load(data, b.name)[0] if x.name == b.name][0]
        from_render(orig, data, b, mode=a.mopp)
    elif f:
        tris = np.concatenate([s["V"][s["I"]] for s in b.subs])
        apply(b, f, mode=a.mopp)
        if not a.no_render:
            data = render_displace(data, f, tris)
    else:
        raise Refuse("nothing to do: pass --list, --check, --bump, --ridge, --heightmap or --from-render")
    b2 = [x for x in load(data, b.name)[0] if x.name == b.name][0]
    ok, n = b2.check()
    print(f"{b.name}: {ok}/{n} triangles reachable after the edit")
    if ok < before[b.name]:
        raise Refuse("some triangles are no longer reachable; not writing the pack")
    if a.out:
        open(a.out, "wb").write(data)
        print("wrote", a.out)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except Refuse as e:
        sys.exit(str(e))
