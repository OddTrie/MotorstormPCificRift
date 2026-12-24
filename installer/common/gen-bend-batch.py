"""Generate an 8-vertices-at-a-time version of the vertex bend loop in
jobmod_48b4ef089938_e0D70 (outer loop 4560, per-joint loop 40D8).

The job moves every vertex through a chain of joints, one vertex at a time. The
vertices are independent, so this runs the lifted code of one vertex symbolically,
32-bit lane by lane: a lane that is the same for all vertices stays a normal
spu_helpers.h op, any other lane becomes one 8-wide AVX2 op (one vertex per lane).
Same results as the lifted code: the float ops are the same x86 ops under the same
MXCSR as spu_helpers.h, and if any result leaves the range where those are exact,
the batch is dropped and the lifted loop does those vertices.

usage: gen-bend-batch.py <lifted spu_recomp.c> <prefix> <out.inc>
"""
import re, sys
from pathlib import Path

src = Path(sys.argv[1]).read_text(); prefix = sys.argv[2]

def body(addr):
    m = re.search(r'void %sspu_func_%08X\(spu_context\* ctx\) \{\n(.*?)\n\}\n' % (prefix, addr), src, re.S)
    if not m: sys.exit('function %X not found' % addr)
    return [l.strip() for l in m.group(1).splitlines()
            if l.strip() and not l.strip().startswith('/*') and not re.fullmatch(r'loc_\w+:', l.strip())]

M32 = 0xFFFFFFFF
FLOAT = {'fa', 'fs', 'fm', 'fma', 'fms', 'fnms'}
OBSERVE = {'frest', 'xor', 'sel', 'blend', 'cgtkey', 'and', 'rotl2'}   # ops that see the sign of a zero

class Gen:
    def __init__(s):
        s.n = 0; s.code = []; s.memo = {}
    def new(s, p):
        s.n += 1; return '%s%d' % (p, s.n)
    # ---- emit: varying op (deduplicated), uniform op
    def v(s, op, *a, **k):
        key = (op,) + a + tuple(sorted(k.items()))
        if key in s.memo: return s.memo[key]
        d = ('v', s.new('v')); s.memo[key] = d
        s.code.append(dict(d=d[1], op=op, a=a, k=k)); return d
    def u(s, text, deps=()):
        key = ('U', text)
        if key in s.memo: return s.memo[key]
        n = s.new('w'); s.memo[key] = n
        s.code.append(dict(d=n, op='U', a=deps, k={}, text=text)); return n

g = Gen()
# register values:
#   ('U', name)            uniform u128 C variable
#   ('C', (w0,w1,w2,w3))   constant
#   ('A', reg, off)        per-vertex address: gpr[reg] at batch start + 16 * vertex + off (gpr[reg] is 16-aligned)
#   ('L', [lane, ...])     lanes: ('c', value) | ('l', uname, lane) | ('v', name)
def C(*w): return ('C', tuple(x & M32 for x in w))
def splat(x): return C(x, x, x, x)
def lanes(r):
    if r[0] == 'C': return [('c', x) for x in r[1]]
    if r[0] == 'U': return [('l', r[1], i) for i in range(4)]
    if r[0] == 'L': return list(r[1])
    sys.exit('address used as data: %r' % (r,))
def pack(l):
    if all(x[0] == 'c' for x in l): return ('C', tuple(x[1] for x in l))
    if all(x[0] == 'l' and x[1] == l[0][1] and x[2] == i for i, x in enumerate(l)): return ('U', l[0][1])
    return ('L', l)
finite = set(); mask = set(); small = set(); aligned = set()   # facts about varying names

def utext(r):
    if r[0] == 'U': return r[1]
    if r[0] == 'C': return 'bend_c(0x%Xu,0x%Xu,0x%Xu,0x%Xu)' % r[1]
    if r[0] == 'L' and all(x[0] in 'cl' for x in r[1]):
        return 'bend_c(%s)' % ','.join('0x%Xu' % x[1] if x[0] == 'c' else '%s._u32[%d]' % (x[1], x[2]) for x in r[1])
    return None
def deps(*rs):
    d = []
    for r in rs:
        if r[0] == 'U': d.append(('u', r[1]))
        if r[0] == 'L': d += [('u', x[1]) for x in r[1] if x[0] == 'l']
    return tuple(d)

def words(ctl):      # shufb control -> source word index (0-7) per result word, or None
    out = []
    for w in ctl:
        b = [(w >> s) & 255 for s in (24, 16, 8, 0)]
        if b[0] & 3 or b[0] > 28 or b != [b[0], b[0] + 1, b[0] + 2, b[0] + 3]: sys.exit('unsupported shuffle %08X' % w)
        out.append(b[0] >> 2)
    return out

def rotbytes(r, sh):
    l = lanes(r); sh &= 15; k, b = sh >> 2, sh & 3
    if not b: return pack([l[(i + k) & 3] for i in range(4)])
    return ('L', [g.v('rotl2', l[(i + k) & 3], l[(i + k + 1) & 3], b=8 * b) for i in range(4)])

def const_op(op, a):
    f = {'ori': lambda x, i: x | (i & M32), 'andi': lambda x, i: x & (i & M32), 'ai': lambda x, i: (x + i) & M32,
         'shli': lambda x, i: (x << (i & 63)) & M32 if (i & 63) < 32 else 0}.get(op)
    return f

class State:
    def __init__(s, reg, tmp=None): s.r = reg; s.tmp = tmp

def ev(st, op, args):
    """value of one lifted spu_ call"""
    R = []
    for a in args:
        m = re.fullmatch(r'ctx->gpr\[(\d+)\]', a)
        R.append(st.r[int(m[1])] if m else a)
    I = lambda i: int(R[i], 0)
    if op == 'il' or op == 'ila': return splat(I(0))
    if op == 'ilhu': return splat(I(0) << 16)
    if op == 'iohl': return C(*[x | (I(1) & 0xFFFF) for x in R[0][1]])
    if op == 'fsmbi':
        if I(0): sys.exit('fsmbi')
        return splat(0)
    if op == 'cwd':                       # gpr[1] is 16-aligned (checked at run time)
        if R[0] != ('U', 'g1'): sys.exit('cwd base')
        c = [0x10111213, 0x14151617, 0x18191A1B, 0x1C1D1E1F]; c[(I(1) & 15) >> 2] = 0x00010203
        return C(*c)
    if R[0][0] == 'A':                    # per-vertex address arithmetic
        if op == 'ai': return ('A', R[0][1], R[0][2] + I(1))
        if op in ('ori', 'shlqbyi') and I(1) == 0: return R[0]
        sys.exit('address op ' + op)
    if op in ('ori', 'shlqbyi', 'rotqbyi') and I(1) == 0: return R[0]
    if op == 'rotqbyi': return rotbytes(R[0], I(1))
    if op == 'rotqby':
        if R[1][0] == 'A': return rotbytes(R[0], R[1][2])
        if R[1][0] == 'L':
            x = R[1][1][0]
            if x[1] not in aligned: sys.exit('rotqby by unaligned')
            return rotbytes(R[0], dict(aligned_off).get(x[1], 0))
    if op == 'shufb' and R[2][0] == 'C':
        l = lanes(R[0]) + lanes(R[1])
        return pack([l[w] for w in words(R[2][1])])
    reg = [x for x in R if isinstance(x, tuple)]
    t = [utext(x) if isinstance(x, tuple) else x for x in R]
    if all(x is not None for x in t):     # same for every vertex
        cf = const_op(op, None)
        if cf and R[0][0] == 'C': return C(*[cf(x, I(1)) for x in R[0][1]])
        return ('U', g.u('spu_%s(%s)' % (op, ', '.join(t)), deps(*reg)))
    L = [lanes(x) if isinstance(x, tuple) else [x] * 4 for x in R]
    out = []
    for i in range(4):
        a = [x[i] for x in L]
        if all(not isinstance(x, tuple) or x[0] != 'v' for x in a) and op != 'x':
            # a lane that is still uniform: compute it once
            q = ['bend_s(%s)' % ('0x%Xu' % x[1] if x[0] == 'c' else '%s._u32[%d]' % (x[1], x[2])) if isinstance(x, tuple) else x for x in a]
            out.append(('l', g.u('spu_%s(%s)' % (op, ', '.join(q)), tuple(('u', x[1]) for x in a if isinstance(x, tuple) and x[0] == 'l')), 0)); continue
        if op in FLOAT: r = g.v(op, *a); finite.add(r[1])
        elif op == 'frest' or op == 'frsqest': r = g.v(op, a[0])
        elif op == 'fi': r = g.v('fi', a[0], a[1])
        elif op == 'fcgt':
            fin = all(x[0] == 'c' and (x[1] >> 23 & 255) != 255 or x[1] in finite for x in a)
            r = g.v('cgt' if fin else 'cgtkey', *a); mask.add(r[1])
        elif op == 'ceqi': r = g.v('ceq', a[0], ('c', int(a[1], 0) & M32)); mask.add(r[1])
        elif op == 'selb':
            r = g.v('blend' if a[2][1] in mask else 'sel', *a)
            if a[2][1] in mask and all(x[0] == 'c' and (x[1] >> 23 & 255) != 255 or x[1] in finite for x in a[:2]): finite.add(r[1])
        elif op == 'xor':
            r = g.v('xor', *a)
            if a[1] == ('c', 0x80000000) and a[0][1] in finite: finite.add(r[1])
        elif op == 'andi':
            r = g.v('and', a[0], ('c', int(a[1], 0) & M32)); small.add(r[1])
        elif op == 'ai': r = g.v('add', a[0], ('c', int(a[1], 0) & M32))
        elif op == 'a': r = g.v('add', *a)
        elif op == 'shli': r = g.v('shl', a[0], b=int(a[1], 0))
        elif op in ('csflt', 'cuflt'):
            if int(a[1], 0) != 155 or (op == 'cuflt' and a[0][1] not in small): sys.exit(op)
            r = g.v('i2f', a[0]); finite.add(r[1])
        elif op == 'cflts':
            if int(a[1], 0) != 173: sys.exit(op)
            r = g.v('f2i', a[0])
        else: sys.exit('no 8-wide form of ' + op)
        out.append(r)
    # table addresses: table base (16-aligned) + 32 * index
    if op == 'a' and R[0][0] == 'L' and R[1][0] == 'U' and out[0][0] == 'v': aligned.add(out[0][1]); aligned_off[out[0][1]] = 0
    if op == 'ai' and R[0][0] == 'L' and R[0][1][0][1] in aligned:
        aligned.add(out[0][1]); aligned_off[out[0][1]] = aligned_off[R[0][1][0][1]] + I(1)
    if all(x[0] != 'v' for x in out):
        t = utext(('L', out)); return ('U', g.u(t, deps(('L', out))))
    return ('L', out)
aligned_off = {}

LINE = re.compile(r'ctx->gpr\[(\d+)\] = spu_(\w+)\((.*)\);')
def split(a):
    o, d, c = [], 0, ''
    for ch in a:
        if ch == ',' and not d: o.append(c.strip()); c = ''; continue
        d += (ch == '(') - (ch == ')'); c += ch
    return o + [c.strip()]
stores = []
MASKQ = (0x00010203, 0x04050607, 0x08090A0B, 0x10111213)      # local store 0x4EC0, checked at run time
def addr(st, e):
    """'ctx->gpr[A]._u32[0] + X' -> (register value, X as int)"""
    m = re.fullmatch(r'ctx->gpr\[(\d+)\]\._u32\[0\] \+ (?:ctx->gpr\[(\d+)\]\._u32\[0\]|(-?0x[0-9A-Fa-f]+))', e)
    if not m: sys.exit('address ' + e)
    if m[2]:
        b = st.r[int(m[2])]
        if b[0] != 'C': sys.exit('address index ' + e)
        return int(m[1]), st.r[int(m[1])], b[1][0]
    return int(m[1]), st.r[int(m[1])], int(m[3], 16)
def run(st, ls):
    for l in ls:
        m = re.fullmatch(r'spu_ls_write128\(ctx, (.*), ctx->gpr\[(\d+)\]\);', l)
        if m:
            _, b, o = addr(st, m[1])
            if b == ('U', 'g1') and o == 0x60: st.tmp = st.r[int(m[2])]
            elif b[0] == 'A': stores.append((b, o, st.r[int(m[2])]))
            else: sys.exit('store ' + l)
            continue
        m = LINE.fullmatch(l)
        if not m: sys.exit('unexpected line: ' + l)
        d, op, a = int(m[1]), m[2], split(m[3])
        if op == 'ls_read128':
            if a[1] == '0x4EC0': st.r[d] = ('C', MASKQ); continue
            _, b, o = addr(st, a[1])
            if b == ('U', 'g91') and o == 0: st.r[d] = st.tmp
            elif b[0] == 'A': st.r[d] = ('L', [g.v('lda', b=(b[1], (b[2] + o) & ~15, i)) for i in range(4)])
            elif b[0] == 'U': st.r[d] = ('U', g.u('spu_ls_read128(ctx, %s._u32[0] + 0x%Xu)' % (b[1], o & M32), (('u', b[1]),)))
            elif b[0] == 'L' and b[1][0][1] in aligned:
                st.r[d] = ('L', [g.v('ldv', b[1][0], b=((o + aligned_off[b[1][0][1]]) & ~15, i)) for i in range(4)])
            else: sys.exit('load ' + l)
            continue
        st.r[d] = ev(st, op, a)

pro = body(0x4560); p90 = body(0x4090); loop = body(0x40D8); d4 = body(0x40D4); epi = body(0x43A8)
i = next(k for k, l in enumerate(pro) if l.startswith('ctx->gpr[0] = spu_link(0x464C)'))
if pro[i + 1] != 'ctx->gpr[3] = spu_ceq(ctx->gpr[86], ctx->gpr[82]);': sys.exit('4560 tail')
pro = [l for l in pro[:i] if not l.startswith('ctx->gpr[82] =')]
j = next(k for k, l in enumerate(p90) if l.startswith('if (ctx->gpr[8]._u32[0] != 0)')); p90 = p90[:j]
if not loop[-2].startswith('if (ctx->gpr[40]._u32[0] == 0)'): sys.exit('40D8 tail')
loop = loop[:-2]
if d4[0] != 'spu_ls_write128(ctx, ctx->gpr[50]._u32[0] + 0x0, ctx->gpr[41]);': sys.exit('40D4')
if not epi[-1].startswith('SPU_RET'): sys.exit('43A8 tail')
epi = epi[:-1]

class Regs(dict):
    def __missing__(s, k):
        ent.add(k); s[k] = ('U', 'g%d' % k); return s[k]
ent = set()
st = State(Regs()); st.r[80] = ('A', 80, 0); st.r[81] = ('A', 81, 0)
for n, w in (92, 2), (93, 0), (94, 1):       # insert-word masks that 4420 set up (checked at run time)
    c = [0x10111213, 0x14151617, 0x18191A1B, 0x1C1D1E1F]; c[w] = 0x00010203; st.r[n] = C(*c)
run(st, pro); run(st, p90)
A, g.code = g.code, []; keep = dict(g.memo)

rd, wr = [], set()
for l in loop:
    m = LINE.fullmatch(l)
    for n in map(int, re.findall(r'ctx->gpr\[(\d+)\]', l[l.index('='):])):
        if n not in wr and n not in rd: rd.append(n)
    wr.add(int(m[1]))
phi = [n for n in rd if n in wr]
def try_loop(var):
    g.code = []; g.memo = {k: v for k, v in keep.items() if k[0] == 'U' and 'ls_read' not in k[1]}
    s2 = State(Regs(st.r), st.tmp)
    for n in phi: s2.r[n] = ('L', [('v', 'p%d_%d' % (n, i)) for i in range(4)]) if n in var else ('U', 'q%d' % n)
    run(s2, loop); return s2
var = {n for n in phi if st.r[n][0] == 'L'}
while True:
    s2 = try_loop(var); more = {n for n in phi if n not in var and s2.r[n][0] == 'L'}
    if not more: break
    var |= more
B, g.code = g.code, []; g.memo = {}
cond = s2.r[40]
if cond[0] != 'U': sys.exit('loop exit depends on the vertex')
back = {n: s2.r[n] for n in phi}             # values the next joint starts from
for n in var: s2.r[n] = ('L', [('v', 'p%d_%d' % (n, i)) for i in range(4)])
run(s2, epi); E = g.code
if len(stores) != 1 or stores[0][0] != ('A', 81, 0): sys.exit('stores %r' % stores)

# ---- liveness, over the epilogue, the loop (to a fixpoint) and the prologue
live = set()
def need(x):
    if x[0] == 'v' or x[0] == 'l' or x[0] == 'u': live.add(x[1])
def sweep(code):
    for c in reversed(code):
        if c['d'] in live:
            for x in c['a']: need(x)
for x in lanes(stores[0][2]): need(x)
sweep(E)
live.add(cond[1])
while True:
    n0 = len(live); sweep(B)
    for n in phi:
        if n in var:
            for i, x in enumerate(back[n][1]):
                if 'p%d_%d' % (n, i) in live: need(x)
        elif 'q%d' % n in live: live.add(back[n][1])
    if len(live) == n0: break
for n in phi:
    if n in var:
        for i, x in enumerate(lanes(st.r[n])):
            if 'p%d_%d' % (n, i) in live: need(x)
    elif 'q%d' % n in live and st.r[n][0] == 'U': live.add(st.r[n][1])
sweep(A)
# which float results have to turn -0 into +0 (as the SPU does)
norm = set()
for code in (A, B, E):
    for c in code:
        if c['d'] in live and c['op'] in OBSERVE: norm |= {x[1] for x in c['a'] if x[0] == 'v'}
for x in lanes(stores[0][2]) + [x for n in var for x in lanes(back[n]) + lanes(st.r[n])]:
    if x[0] == 'v': norm.add(x[1])

def V(x): return x[1] if x[0] == 'v' else 'B8(0x%Xu)' % x[1] if x[0] == 'c' else 'B8(%s._u32[%d])' % (x[1], x[2])
cnt = [0]
def text(c):
    d, op, a, k = c['d'], c['op'], c['a'], c['k']
    if op == 'U': return 'const u128 %s = %s;' % (d, c['text'])
    cnt[0] += 1
    t = [V(x) for x in a]
    if op in FLOAT: return 'const __m256i %s = bend_%s%s(&hi, %s);' % (d, op, '' if d in norm else '_z', ', '.join(t))
    if op in ('lda',): return 'const __m256i %s = bend_lda(ctx, g%d._u32[0] + 0x%Xu, %d, n);' % (d, k['b'][0], k['b'][1] & M32, k['b'][2])
    if op == 'ldv': return 'const __m256i %s = bend_ldv(ctx, %s, 0x%Xu, %d);' % (d, t[0], k['b'][0] & M32, k['b'][1])
    if op in ('rotl2', 'shl'): return 'const __m256i %s = bend_%s(%s);' % (d, op, ', '.join(t + [str(k['b'])]))
    if op == 'cgt': return 'const __m256i %s = bend_cgt(&hi, %s);' % (d, ', '.join(t))
    if op == 'f2i': return 'const __m256i %s = bend_f2i(&hi, %s);' % (d, t[0])
    return 'const __m256i %s = bend_%s(%s);' % (d, op, ', '.join(t))
o = []
emit = lambda code, ind: o.extend(ind + text(c) for c in code if c['d'] in live)
o += ['/* Generated by gen-bend-batch.py from %s 4560/4090/40D8/43A8 -- do not edit. */' % prefix,
      '#include "../../runtime/spu/spu_bend.h"', '#if SPU_BEND_OK',
      '/* Vertices [0, n) of the batch at gpr[80] / gpr[81]; 0 = a value left the exact range, nothing written. */',
      'BEND_I int bend_body(spu_context* ctx, int n, const int exact) {',
      '    bend_acc hi = {_mm256_setzero_si256(), exact};']
ent |= {80, 81}
o += ['    const u128 g%d = ctx->gpr[%d];' % (n, n) for n in sorted(ent) if n in (80, 81) or 'g%d' % n in live or 'g%d' % n in {x[1] for c in A + B for x in c['a']}]
emit(A, '    ')
for n in phi:
    if n in var: o += ['    __m256i p%d_%d = %s;' % (n, i, V(x)) for i, x in enumerate(lanes(st.r[n])) if 'p%d_%d' % (n, i) in live]
    else: o.append('    u128 q%d = %s;' % (n, utext(st.r[n])))
o += ['    for (;;) {']; na = cnt[0]; emit(B, '        ')
nb = cnt[0] - na
for n in phi:
    if n in var: o += ['        p%d_%d = %s;' % (n, i, V(x)) for i, x in enumerate(back[n][1]) if 'p%d_%d' % (n, i) in live]
    else: o.append('        q%d = %s;' % (n, back[n][1]))
o += ['        if (%s._u32[0] != 0) break;' % cond[1], '        if (!exact && !bend_ok(hi.m)) return 0;', '    }']
emit(E, '    ')
o += ['    if (!exact && !bend_ok(hi.m)) return 0;',
      '    bend_st(ctx, g81._u32[0], n, %s);' % ', '.join(V(x) for x in lanes(stores[0][2])), '    return 1;', '}',
      'static __attribute__((noinline)) int bend_batch(spu_context* ctx, int n) { return bend_body(ctx, n, 0); }',
      'static __attribute__((noinline)) int bend_batch_exact(spu_context* ctx, int n) { return bend_body(ctx, n, 1); }',
      'SPU_BEND_DRIVER(bend_batch)', '#endif', '']
Path(sys.argv[3]).write_text('\n'.join(o))
print('bend batch: %d ops of 8 vertices per joint, loop state %s, uniform %s' % (nb, sorted(var), sorted(set(phi) - var)))
