"""Turn the lifted PPU code (recompiled/ppu_recomp_*.cpp) into ordinary C++ functions.

The lifted code keeps every PS3 register in one big struct, repeats overlapping pieces of code
and carries a lot that is not code at all. This keeps only what the game can reach and writes
each function once, with real parameters and results. Registers, condition flags and the private
part of the stack frame are local variables, so the compiler can treat it as normal code.

    python ppu_native.py <recompiled dir> <EBOOT.functions.json> <EBOOT.elf> <output dir>

The output directory holds a complete RECOMP_DIR for the port's build (CMakeLists.txt sees ppu_nat.h).

func_XXXXXXXX(ctx) stays as a thin entry for calls through pointers, callbacks and threads.
A function the port edits by hand, or one with a statement this does not know, is written in its
old form (only the reachable part) and called through ctx.
"""
import bisect, collections, glob, json, os, re, sys
from concurrent.futures import ProcessPoolExecutor

CODE_END = 0xCBDD68
LINES = 45000            # per output file
HUGE = 12000             # lines; optimising such a function takes the compiler minutes
TEST = False             # set by ppu_native_test.py: calls go to recording stand-ins, blocks report themselves
GLUEK = re.compile(r'\(uint32_t\)(0x[0-9A-F]+) << 16|\(int64_t\)\((-?(?:0x)?[0-9A-F]+)\);$')
EXT = set()              # declarations hand edits brought along
TABLES = {}                # the last run's tables, for the test
NEVER = {0x749530, 0x6F54A0, 0x73B660}        # std::terminate, abort, _Unwind_Resume (no exception is ever caught here)
GLUE = re.compile(r'^r2 = r2 \+ \(int64_t\)(\(int32_t\)\(\(uint32_t\)0x[0-9A-F]+ << 16\)|\(-?(0x)?[0-9A-F]+\));$')

# ---- registers as bits of one integer -------------------------------------------------------
G, F, V, C = 0, 32, 64, 96                      # r0-31, f0-31, v0-31, cr fields 0-7
CTR, LR, XER = 104, 105, 106
def bits(b, *rs): return sum(1 << (b + r) for r in rs)
NONVOL = bits(G, *range(14, 32)) | bits(F, *range(14, 32)) | bits(V, *range(20, 32)) | bits(C, 2, 3, 4)
FIXED = bits(G, 2, 13)                           # table pointer, thread pointer
ALL = (1 << 107) - 1
VOL = ALL & ~NONVOL & ~FIXED & ~bits(G, 1)
ABI_ARGS = bits(G, *range(3, 11)) | bits(F, *range(1, 14)) | bits(V, *range(2, 14))
ABI_RET = bits(G, 3, 4) | bits(F, 1, 2) | bits(V, 2)

def each(m):
    while m:
        b = m & -m
        yield b.bit_length() - 1
        m ^= b

def name(r):
    return ('r%d' % r if r < 32 else 'f%d' % (r - 32) if r < 64 else 'v%d' % (r - 64) if r < 96
            else 'c%d' % (r - 96) if r < 104 else ('ctr', 'lr', 'xer')[r - 104])
def ctype(r): return 'uint64_t' if r < 32 or r in (CTR, LR) else 'double' if r < 64 else 'ppu_vr' if r < 96 else 'uint32_t'
def slot(r):  # where it lives in ctx
    return 'ctx->gpr[%d]' % r if r < 32 else 'ctx->fpr[%d]' % (r - 32) if r < 64 else 'ctx->vr[%d]' % (r - 64) if r < 96 else None

# ---- reading the lifted code ------------------------------------------------------------------
HEAD = re.compile(rb'^void func_([0-9A-F]{8})\(ppu_context\* ctx\) \{')

def index(path):
    out, o, ext = [], 0, []
    with open(path, 'rb') as f:
        for l in f:
            if l.startswith(b'void func_'):
                m = HEAD.match(l)
                if m: out.append((int(m[1], 16), o))
            elif l.startswith(b'extern "C"') and l.rstrip().endswith(b';'): ext.append(l.decode('latin-1').strip())
            o += len(l)
    return path, out, ext

LAB = re.compile(r'loc_([0-9A-F]{8}):')
GOTO = re.compile(r'goto loc_([0-9A-F]{8})')
CALLED = re.compile(r'func_([0-9A-F]{8})')
END = re.compile(r'^(return;|goto loc_|\{ g_trampoline_fn|switch)|return; *(/\*.*\*/)?;?$')

def body(path, off):
    """[(label or None, [statements])] of what the entry reaches; None if it has braces across lines"""
    with open(path, 'rb') as f:
        f.seek(off); f.readline(); ls = []
        for l in f:
            if l.startswith(b'}'): break
            ls.append(l.decode('latin-1').strip())
    if ls and ls[0].startswith('PPU_MM_SNAP'): ls = ls[1:]
    for i, l in enumerate(ls):                   # the one hand edit that spans lines
        if l == 'ms_box_bad(ctx);' and ls[i - 1].startswith('if (__builtin_expect('): ls[i - 1:i + 5] = [' '.join(ls[i - 1:i + 5])]; break
    if sum(l.count('{') - l.count('}') for l in ls) or any(l.count('{') != l.count('}') for l in ls): return ls, None
    bl = [[None, []]]
    for t in ls:
        m = LAB.match(t)
        if m:
            bl.append([int(m[1], 16), []]); t = t[13:].strip().lstrip(';').strip()
        t = re.sub(r'\s*/\*(?!.*/\*).*\*/;?$', '', t).strip()
        if not t or t.startswith('/*'): continue
        bl[-1][1].append(t)
        if not t.startswith('if ') and END.search(t): bl.append([None, []])
    ix = {b[0]: i for i, b in enumerate(bl) if b[0] is not None}; seen = set(); w = [0]
    while w:
        i = w.pop()
        if i in seen or i >= len(bl): continue
        seen.add(i); b = bl[i][1]
        for t in b: w += [ix[int(g, 16)] for g in GOTO.findall(t)]
        if not b or b[-1].startswith('if ') or not END.search(b[-1]): w.append(i + 1)
    keep = sorted(seen)
    return ls, [bl[i] for i in keep]

# ---- statements -------------------------------------------------------------------------------
RG = re.compile(r'ctx->(gpr|fpr|vr)\[(\d+)\]')
BASE = {'gpr': G, 'fpr': F, 'vr': V}
def rn(m): return ('r', 'f', 'v')[('gpr', 'fpr', 'vr').index(m[1])] + m[2]

CRSET = re.compile(r'ctx->cr = \(ctx->cr & ~\(0xFu << (\d+)\)\) \| \((cr_val|field) << (\d+)\);')
SOBIT = re.compile(r'\(\(ctx->xer >> 31\) & 1u\)')
RC0 = re.compile(r'\{ int64_t _r = \(int64_t\)(.*?); uint32_t _c = .*?ctx->cr = \(ctx->cr & 0x0FFFFFFFu\) \| \(_c << 28\); \}')
C6 = re.compile(r'ctx->cr = \(ctx->cr & ~0xF0u\) \| \(_c6 << 4\);')
CRBIT = re.compile(r'\(\(ctx->cr >> (\d+)\) & 1\)')
CRBITX = re.compile(r'\(ctx->cr >> \(31 - (\d+)\)\) & 1')
CRBITSET = re.compile(r'ctx->cr = \(ctx->cr & ~\(1u << \(31 - (\d+)\)\)\) \| \((.*?) << \(31 - (\d+)\)\);')
STCX = re.compile(r'ctx->cr = \(ctx->cr & ~\(0xFu << 28\)\) \| \(_sc \? \(2u << 28\) : 0u\) \| \(\(ctx->xer >> 31\) << 28\);')
MTCR = re.compile(r'ctx->cr = \(ctx->cr & 0x([0-9A-F]{8})u\) \| \(\(uint32_t\)ctx->gpr\[(\d+)\] & 0x([0-9A-F]{8})u\);')
MCRF = re.compile(r'uint32_t field = \(ctx->cr >> (\d+)\) & 0xF;')
CRMASK = re.compile(r'ctx->cr & 0x([0-9A-F]{8})u')
CALL = re.compile(r'^ctx->lr = 0x([0-9A-F]{8}); func_([0-9A-F]{8})\(ctx\); DRAIN_TRAMPOLINE\(ctx\);$')
ICALL = re.compile(r'^(?:ctx->lr = 0x([0-9A-F]{8}); |ctx->ctr = \(uint32_t\)ctx->lr; )ps3_indirect_call\(ctx\); DRAIN_TRAMPOLINE\(ctx\);$')
JMP = re.compile(r'\{ g_trampoline_fn = \(void\(\*\)\(void\*\)\)func_([0-9A-F]{8}); return; \}')
CTRDEC = '--ctx->ctr'

def crsplit(t):
    """condition register text -> separate fields"""
    def fld(shift): return 7 - int(shift) // 4
    t = SOBIT.sub('0u', t)                       # nothing in the game's code sets XER[SO]
    t = RC0.sub(lambda m: 'c0 = ppu_cr_s((int64_t)%s, 0);' % m[1], t)
    t = CRSET.sub(lambda m: 'c%d = %s;' % (fld(m[1]), m[2]), t)
    t = C6.sub('c6 = _c6;', t)
    t = STCX.sub('c0 = _sc ? 2u : 0u;', t)
    t = CRBITSET.sub(lambda m: 'c%d = (c%d & ~(1u << %d)) | ((%s) << %d);' % (int(m[1]) // 4, int(m[1]) // 4, 3 - int(m[1]) % 4, m[2], 3 - int(m[1]) % 4), t)
    t = MCRF.sub(lambda m: 'uint32_t field = c%d;' % fld(m[1]), t)
    t = CRBITX.sub(lambda m: '(c%d >> %d) & 1' % (int(m[1]) // 4, 3 - int(m[1]) % 4), t)
    t = CRBIT.sub(lambda m: '((c%d >> %d) & 1)' % (fld(m[1]), int(m[1]) % 4), t)
    def mtcr(m):
        k = int(m[3], 16); out = ''
        for i in range(8):
            if (k >> (28 - 4 * i)) & 15 == 15: out += 'c%d = ((uint32_t)ctx->gpr[%s] >> %d) & 15; ' % (i, m[2], 28 - 4 * i)
        return out.strip() if (~int(m[1], 16) & 0xFFFFFFFF) == k else m[0]
    t = MTCR.sub(mtcr, t)
    t = CRMASK.sub(lambda m: '|'.join('(uint64_t)(c%d << %d)' % (i, 28 - 4 * i) for i in range(8) if (int(m[1], 16) >> (28 - 4 * i)) & 15), t)
    t = t.replace('= ctx->cr;', '= ' + '|'.join('(uint64_t)(c%d << %d)' % (i, 28 - 4 * i) for i in range(8)) + ';')
    return t

DEFS = [re.compile(p) for p in (
    r'(?<![\w.\]])(r\d+|f\d+|c\d|ctr|lr|xer) (?:[-+|])?= ',
    r'memcpy\(&(f\d+|v\d+),', r'memset\(&(v\d+),', r'vm_raw_ld16\(&(v\d+),',
    r'vmx_\w+\(&(v\d+),', r'ppu_vst\w*\(&(v\d+),',
    r'\* ?[dp] ?= ?\((?:const )?\w+\*\)&(v\d+);', r'\(\(uint8_t\*\)&(v\d+)\)\[i\] =',
    r'memcpy\(\(uint8_t\*\)&(v\d+) \+')]
WORD = re.compile(r'\b(r\d+|f\d+|v\d+|c[0-7]|ctr|lr|xer)\b')
NUM = {name(i): i for i in range(107)}
XERRMW = re.compile(r'&xer|xer = \(xer & ~\(1u << 29\)\)|(?<![\w.])xer = ')
XER_USE = re.compile(r'\bxer\b')

def defuse(t):
    """(uses, defs) of one local-variable statement line"""
    u = d = 0; late = 0                          # late: written through a pointer taken first, so still readable
    for st in ([t] if ' for' in t or 'for(' in t else re.split(r'(?<=;) ', t)):
        dd = 0; pos = {}
        for i, p in enumerate(DEFS):
            for m in p.finditer(st):
                dd |= 1 << NUM[m[1]]; late |= (i == 6) << NUM[m[1]]; pos[m.start(1)] = '+=' in m[0] or '-=' in m[0] or '|=' in m[0]
        uu = 0
        for m in WORD.finditer(st):
            if m.start(1) in pos and not pos[m.start(1)]: continue
            uu |= 1 << NUM[m[1]]
        if '&xer' in st: dd |= 1 << XER
        if XER_USE.search(XERRMW.sub('', st)): uu |= 1 << XER
        else: uu &= ~(1 << XER)                  # only the carry bit is ever used, and this sets it
        if '--ctr' in st: dd |= 1 << CTR
        if st.startswith('if ') and not st.startswith('if ((--ctr'): dd = dd if '--ctr' in st else 0
        u |= uu & ~(d & ~late); d |= dd
    return u, d

PURE = re.compile(r'vm_write|VM_RAW_ST|vm_raw_st|ctx|vm_base|PPU_FENCE|ppu_st|xer = |ppu_mtfsf')
class Op:
    __slots__ = ('k', 't', 'u', 'd', 'to', 'x', 'x2', 'pure')    # kind, text, uses, defs, target, extra
    def __init__(s, k, t='', u=0, d=0, to=None, x=None): s.k = k; s.t = t; s.u = u; s.d = d; s.to = to; s.x = x; s.pure = False

VZERO = re.compile(r'\{ uint64_t\* d = \(uint64_t\*\)&(v\d+); uint64_t\* a = \(uint64_t\*\)&(v\d+); uint64_t\* b = \(uint64_t\*\)&\2; d\[0\] = a\[0\] \^ b\[0\]; d\[1\] = a\[1\] \^ b\[1\]; \}$')
LSWI = re.compile(r'ea = (0|ctx->gpr\[(\d+)\]); uint32_t n = (\d+), rt = (\d+); for')
SAMEX = re.compile(r'^(r\d+) = (r\d+) \^ \2;$')
# ---- calls into the port that hand edits put in the game's code: registers they read, registers they change, text after
HOOKS = {
    'ms_autopilot_axis': ((3,), (F + 1,), ''), 'motorstorm_ring_spawn_skip': ((3,), (), ''), 'ms_prefetch': ((4,), (), ''), 'ms_prefetch_note': ((4, 5, 6), (), ''),
    'ms_track_count': ((LR,), (3,), ''), 'ms_track_num': ((3, LR), (3,), ''), 'ms_menu_layout': ((4,), (), ''),
    'lockdiag_rel': ((3,), (), ''), 'lockdiag_acq': ((29,), (), ''), 'ms_tracks_add': ((1, 2), (3,), ''),
    'ms_autopilot_boost': ((1, 2, 3), (3,), ''), 'ms_autopilot_ai_update': ((2, 3, 5, 6, 7, F + 1), (), ''), 'ms_autopilot_ai_pre': ((4, 5, 6), (), ''),
    'ms_autopilot_list': ((1, 3), (3,), ''), 'ms_aspect_get': ((LR, F + 1), (F + 1,), ''),
    'ms_shake_rate': ((3, 4), (), '')}
HOOK = re.compile(r'^(if \((!ctx->gpr\[(\d+)\]\) )?)?\(?(\w+)\((ctx(?:, \d+)?)\)(\)? return)?;$')
HOOKV = re.compile(r'^ctx->gpr\[(\d+)\] = (ms_\w+)\((ctx, )?(?:\(uint32_t\)ctx->gpr\[(\d+)\]|ctx)\);$')
# what the port looks at behind a call or system call: return address of the call (or the function) -> registers
EXPOSE = {0x435F50: (28,), 0x33B0D8: (31,)}
EXPOSE_SYS = {0x4B63F0: (29, 31), 0x4B63E0: (29, 31), 0x72E1E0: (30,)}
KEEPLR = {0x435F28, 0x435EB0}                    # functions whose saved return address the port reads from the stack
BACKTRACE = 0x43BA18                             # walks the stack frames for a log; there are none now
def hook(t):
    if t == 'if (!ctx->gpr[10]) ms_cells_seen(ctx);':
        return [Op('s', 'if (!r10 && (int32_t)r12 > 4) { const int n = (int32_t)r12 - 1; if (ppu_cells_seen(r11, r3, n)) r8 = 1; r10 += (uint64_t)n; r11 += 4 * (uint64_t)n; }', bits(G, 3, 8, 10, 11, 12), bits(G, 8, 10, 11))]
    m = HOOK.match(t)
    if m and m[4] in HOOKS:
        rd, wr, _ = HOOKS[m[4]]; u = d = 0; a = ''
        for r in rd: u |= 1 << r; a += '%s = %s; ' % (slot(r) or 'ctx->lr', name(r))
        c = '%shk = %s(%s);' % (a, m[4], m[5]) if m[6] else '%s%s(%s);' % (a, m[4], m[5])
        if m[3]: c = 'if (!r%s) { %s }' % (m[3], c); u |= 1 << int(m[3])
        for r in wr: d |= 1 << r; c += ' %s = %s;' % (name(r), slot(r))
        if m[4] == 'ms_tracks_add': d |= VOL & ~(1 << LR)
        o = [Op('s', c, u, d)]
        if m[6]: o.append(Op('ret', 'hk'))
        return o
    m = HOOKV.match(t)
    if m:
        a = int(m[1]); b = int(m[4] or 3)
        if m[4]: return [Op('s', 'r%d = %s(%s(uint32_t)r%d);' % (a, m[2], m[3] or '', b), 1 << b, 1 << a)]
        return [Op('s', 'ctx->gpr[3] = r3; r%d = %s(ctx);' % (a, m[2]), 1 << 3, 1 << a)]
    if 'ms_box_bad(ctx)' in t:
        c = RG.sub(rn, t).replace('ms_box_bad(ctx);', 'ctx->gpr[14] = r14; ctx->gpr[1] = r1; ms_box_bad(ctx);')
        return [Op('s', c, bits(G, 1, 14, 16, 18, 22), bits(G, 16, 18, 22))]
    return None
OKCTX = re.compile(r'ctx->(reserve_addr|reserve_value|fpscr|vscr)\b|&ctx->vscr')

def parse(t):
    """one lifted statement -> [Op], or None when it is not one of ours"""
    m = CALL.match(t)
    if m: return [Op('s', 'ctx->gpr[%d] = r%d;' % (r, r), 1 << r, 0) for r in EXPOSE.get(int(m[1], 16), ())] + [Op('call', d=0, to=int(m[2], 16), x=int(m[1], 16))]
    m = ICALL.match(t)
    if m:
        a = [] if m[1] else [Op('s', 'ctr = (uint32_t)lr;', 1 << LR, 1 << CTR)]
        return a + [Op('icall', u=1 << CTR | 1 << 2, x=int(m[1], 16) if m[1] else 0)]
    if t == 'ps3_indirect_call(ctx);' or t == 'ps3_indirect_call(ctx); return;': return [Op('ijmp', u=1 << CTR | 1 << 2)]
    if t == 'lv2_syscall(ctx);': return [Op('sys')]
    if t.startswith('ps3_hle_call('): return [Op('hle', t.split(';')[0] + ';')]
    if t.startswith('switch'):
        cs = re.findall(r'case 0x([0-9A-F]{8})u: (goto loc_|\{ g_trampoline_fn = \(void\(\*\)\(void\*\)\)func_)([0-9A-F]{8})', t)
        if not re.search(r'default: ps3_indirect_call\(ctx\); return; \}', t): return None
        return [Op('switch', u=1 << CTR | 1 << 2, x=[(int(a, 16), int(b, 16), c[0] == 'g') for a, c, b in cs])]
    if LSWI.search(t):
        m = LSWI.search(t); ea = '0' if m[1] == '0' else 'r' + m[2]; n = int(m[3]); rt = int(m[4]); ls = []; z = []
        for i in range(0, n, 4):                 # load/store string: whole words, then the bytes that are left
            r = 'r%d' % ((rt + i // 4) & 31); k = n - i
            if 'vm_write8' in t: z += ['vm_write32(ea + %d, (uint32_t)%s);' % (i, r)] if k >= 4 else ['vm_write8(ea + %d, (uint8_t)(%s >> %d));' % (i + j, r, 24 - 8 * j) for j in range(k)]
            else: z.append('%s = %s;' % (r, 'vm_read32(ea + %d)' % i if k >= 4 else ' | '.join('(uint64_t)vm_read8(ea + %d) << %d' % (i + j, 24 - 8 * j) for j in range(k))))
        ls = ['{ uint64_t ea = %s; %s }' % (ea, ' '.join(z))]
        return [Op('s', l, *defuse(l)) for l in ls]
    h = hook(t)
    if h: return h
    m = re.match(r'^if \((.*)\) \{ (ctx->gpr\[(\d+)\] = [^;{}]*;) goto loc_([0-9A-F]{8}); \}$', t)
    if m:                                        # hand edit: set a register and leave
        c = RG.sub(rn, m[1]); a = RG.sub(rn, m[2]); u, d = defuse('if (%s)' % c); u2, d2 = defuse(a)
        return [Op('s', 'hk = %s;' % c, u, 0), Op('s', 'if (hk) %s' % a, u2 | d2, d2), Op('goto', 'hk', 0, 0, int(m[4], 16))]
    m = re.match(r'^if \((.*)\) (ctx->fpr\[\d+\] = __builtin_nextafterf\(.*;)$', t)
    if m:                                        # hand edit: one conditional assignment
        c = RG.sub(rn, m[1]); a = RG.sub(rn, m[2]); u, d = defuse('if (%s)' % c); u2, d2 = defuse(a)
        return [Op('s', 'if (%s) %s' % (c, a), u | u2 | d2, d2)]
    c = '1'; r = t
    if t.startswith('if '):
        m = re.match(r'if \((.*)\) (goto loc_([0-9A-F]{8});|return;|\{ g_trampoline_fn.*\})$', t)
        if not m: return None
        c = RG.sub(rn, crsplit(m[1])).replace('ctx->ctr', 'ctr')
        if 'ctx' in c or '/*' in c: return None
        u, d = defuse('if (%s)' % c); r = m[2]
        if '--ctr' in c: d = 1 << CTR
    else: u = d = 0
    if r.startswith('goto loc_'): return [Op('goto', c, u, d, int(r[9:17], 16))]
    if r == 'return;': return [Op('ret', c, u, d)]
    m = JMP.match(r)
    if m: return [Op('jmp', c, u, d, int(m[1], 16))]
    t = crsplit(t)
    t = RG.sub(rn, t).replace('ctx->ctr', 'ctr').replace('ctx->lr', 'lr').replace('ctx->xer', 'xer')
    if 'ctx' in OKCTX.sub('', t).replace('ppu_mtfsf(ctx, ', ''): return None
    m = SAMEX.match(t)
    if m: t = '%s = 0;' % m[1]
    m = VZERO.match(t)
    if m: t = 'memset(&%s, 0, 16);' % m[1]
    if '_cs_' in t:
        m = re.match(r'uint64_t _cs_(\d+) = (.*);$', t)
        if m: return [Op('s', '_cs_%s = %s;' % (m[1], m[2]), *defuse('x = %s;' % m[2]), x=('cs', int(m[1])))]
        m = re.match(r'r(\d+) = _cs_(\d+);$', t)
        return [Op('s', t, 0, 1 << int(m[1]), x=('uncs', int(m[2])))]
    return [Op('s', t, *defuse(t))]

def load(job):
    """parse the functions of one file: {addr: ('n', blocks) or ('old', lines)}"""
    path, items = job; out = {}
    for a, off in items:
        ls, bl = body(path, off)
        if bl is not None:
            ops = []
            for lab, st in bl:
                o = []
                for t in st:
                    p = parse(t)
                    if p is None: o = t; break
                    o += p
                if isinstance(o, str): ops = o; break
                ops.append((lab, [(x.k, x.t, x.u, x.d, x.to, x.x) for x in o]))
            if not isinstance(ops, str): out[a] = ('n', ops); continue
            why = ops
        else: why = 'braces'
        out[a] = ('old', ls, bl, why)
    return out

# ---- whole program ----------------------------------------------------------------------------
class Block:
    __slots__ = ('ops', 'succ', 'lab', 'use', 'df', 'live')
    def __init__(s): s.ops = []; s.succ = []; s.lab = None; s.use = s.df = s.live = 0

class Fn:
    pass

def build(a, raw, real):
    """flow graph of function a, with the pieces only it jumps to pulled in"""
    f = Fn(); f.a = a; f.bl = []; f.cs = set(); f.entry = {}; todo = [a]; f.entry[a] = 0
    pieces = [a]; f.need = set()
    while todo:
        p = todo.pop(); base = len(f.bl); key = {}; src = []
        for lab, ops in raw[p][1]:               # a block ends at every jump, also a conditional one
            at = 0
            for j, o in enumerate(ops):
                if o[0] in ('goto', 'jmp') and o[1] != '1' and j + 1 < len(ops): src.append((lab, ops[at:j + 1])); lab = None; at = j + 1
            src.append((lab, ops[at:]))
        start = base
        for lab, ops in src:
            b = Block(); b.lab = (p, lab) if lab is not None else None
            if lab is not None: key[lab] = len(f.bl)
            f.bl.append(b)
        f.entry[p] = start
        i = start; f.bl[start].lab = f.bl[start].lab or (p, 0)
        for (lab, ops), b in zip(src, f.bl[start:]):
            ended = False
            for k, t, u, d, to, x in ops:
                o = Op(k, t, u, d, to, x); b.ops.append(o)
                if x and k == 's' and isinstance(x, tuple):
                    f.cs.add((p, x[1])); o.t = re.sub(r'_cs_(\d+)', lambda m: '_cs%s_%s' % ('' if p == a else '%X' % p, m[1]), t)
                if k == 'goto':
                    o.to = key[to]; b.succ.append(o.to); ended = t == '1'
                elif k == 'ret': ended = t == '1'
                elif k in ('ijmp', 'trap'): ended = True
                elif k == 'hle': ended = True
                elif k == 'switch':
                    ended = True; o.x = []
                    for v, w, loc in x:
                        if loc: o.x.append((v, key[w], None)); b.succ.append(key[w])
                        elif w in real or raw[w][0] == 'old': o.x.append((v, None, w))
                        else: o.x.append((v, -1, w)); f.need.add((len(f.bl), w))
                elif k == 'jmp':
                    ended = t == '1'
                    if not (to in real or raw[to][0] == 'old'): o.k = 'goto'; o.to = -to
            if not ended and i + 1 < len(f.bl): b.succ.append(i + 1)
            elif not ended: b.ops.append(Op('ret', '1'))
            i += 1
        # pieces this one jumps to
        for b in f.bl[start:]:
            for o in b.ops:
                t = ([-o.to] if o.k == 'goto' and o.to < 0 else [w for v, i2, w in o.x if i2 == -1] if o.k == 'switch' else [])
                for w in t:
                    if w not in f.entry: f.entry[w] = None; todo.append(w); pieces.append(w)
    for b in f.bl:
        for o in b.ops:
            if o.k == 'goto' and o.to < 0: o.to = f.entry[-o.to]; b.succ.append(o.to)
            elif o.k == 'switch':
                n = []
                for v, i2, w in o.x:
                    if i2 == -1: i2 = f.entry[w]; b.succ.append(i2); w = None
                    n.append((v, i2, w))
                o.x = n
    # split so that every jump target starts a block (they do) and conditional exits stay inside
    f.pieces = pieces
    return f

R1 = 1 << 1
NUMB = r'(-?(?:0x)?[0-9A-Fa-f]+)'
ADJ = re.compile(r'^vm_write64\(r1 \+ ' + NUMB + r', r1\); r1 \+= ' + NUMB + ';$')
LI = re.compile(r'^r(\d+) = \(int64_t\)\(int32_t\)\(' + NUMB + r'\);$')
LIS = re.compile(r'^r(\d+) = \(int64_t\)\(int32_t\)\(\(uint32_t\)(0x[0-9A-F]+) << 16\);$')
ORI = re.compile(r'^r(\d+) = r(\d+) \| (0x[0-9A-F]+);$')
ADDI = re.compile(r'^r(\d+) = r(\d+) \+ \(int64_t\)\(' + NUMB + r'\);$')
ADDR = re.compile(r'^r(\d+) = r(\d+) \+ r(\d+);$')
COPY = re.compile(r'^r(\d+) = (?:r(\d+) \| r\2|ppc_rldicl\(r(\d+), 0, 32\));$')
CHAIN = re.compile(r'^r(\d+) = vm_read64\(r1 \+ 0x0\);$')
FROMLR = re.compile(r'^r(\d+) = lr;$')
FROMCR = re.compile(r'^r(\d+) = \(uint64_t\)\(c0 << 28\).*c7')
MEM = re.compile(r'vm_(read|write)(8|16|32|64)\((?:\(r(\d+) \+ r(\d+)\)|r(\d+)(?: \+ ' + NUMB + r')?)(?=[,)])')
VMEM = re.compile(r'^\{ uint64_t ea = \(\(?r(\d+)(?: \+ r(\d+))?\)?\) & ~0xFULL; vm_raw_(ld|st)16\((?:ea, )?&(v\d+)(?:, ea)?\); \}$')
VELE = re.compile(r'^\{ uint64_t ea = \(r(\d+)(?: \+ r(\d+))?\); ea &= ~(\d)ULL; ')
FSTORE = re.compile(r'^\{ uint64_t tmp; memcpy\(&tmp, &(f\d+), 8\); vm_write64\(.*, tmp\); \}$')
FLOAD = re.compile(r'^\{ uint64_t tmp = vm_read64\(.*?\); memcpy\(&(f\d+), &tmp, 8\); \}$')
STORED = re.compile(r', (?:\(uint32_t\))?\(?(r\d+)\)?\);$')
RLOAD = re.compile(r'^(r\d+) = vm_read64\([^()]*\);$')
TOLR = re.compile(r'^lr = r(\d+);$')
TOCR = re.compile(r'^c\d = \(\(uint32_t\)r\d+ >> ')
SLOT = 1 << 40                                    # state key of a stack slot: offset - SLOT
GREG = re.compile(r'\br(\d+)\b')

def track(f):
    """what registers hold: ('sp', offset from the stack pointer on entry), ('k', constant), ('in', a saved register's
    value on entry). State before each block; None for blocks nothing reaches."""
    def step(o, st):
        if o.k in ('call', 'icall', 'sys'):
            for r in [r for r in st if r >= 0 and VOL >> r & 1]: del st[r]
            return
        if o.k != 's': return
        t = o.t; v = None; to = None
        if 'vm_write' in t or 'vm_raw_st' in t:
            m = MEM.search(t) or VMEM.match(t)
            if m:
                w = m.re is VMEM; a = [st.get(int(r)) for r in ((m[1], m[2]) if w else (m[3], m[4], m[5])) if r]
                if all(a) and any(x[0] == 'sp' for x in a) and all(x[0] != 'in' for x in a):
                    off = sum(x[1] for x in a) + (0 if w else int(m[6] or '0', 0)); size = 16 if w else int(m[2]) // 8
                    for q in [q for q in st if q < 0 and off - 16 < q + SLOT < off + size]: del st[q]
                    q = None if w else FSTORE.match(t) or STORED.search(t)
                    x = st.get(NUM[m[4] if w else q[1]]) if w or q and size == 8 else None
                    if x and x[0] == 'in': st[off - SLOT] = x
        if not o.d: return
        if 'vm_read64(' in t or 'vm_raw_ld' in t:
            w = VMEM.match(t); m = w or MEM.search(t); q = w or FLOAD.match(t) or RLOAD.match(t)
            if m and q:
                a = [st.get(int(r)) for r in ((m[1], m[2]) if w else (m[3], m[4], m[5])) if r]
                if all(a) and any(x[0] == 'sp' for x in a) and all(x[0] != 'in' for x in a):
                    x = st.get(sum(x[1] for x in a) + (0 if w else int(m[6] or '0', 0)) - SLOT)
                    if x: v = x; to = NUM[w[4] if w else q[1]]
        if v is None and o.d & ((1 << 32) - 1 | 1 << LR):
            m = ADJ.match(t)
            if m:
                x = st.get(1); to = 1; v = ('sp', x[1] + int(m[2], 0)) if x else None
            elif LI.match(t): m = LI.match(t); to = int(m[1]); v = ('k', int(m[2], 0))
            elif LIS.match(t): m = LIS.match(t); to = int(m[1]); x = int(m[2], 16) << 16 & 0xFFFFFFFF; v = ('k', x - (1 << 32) if x >> 31 else x)
            elif ADDI.match(t):
                m = ADDI.match(t); to = int(m[1]); x = st.get(int(m[2]))
                if x and x[0] != 'in': v = (x[0], x[1] + int(m[3], 0))
            elif COPY.match(t): m = COPY.match(t); to = int(m[1]); v = st.get(int(m[2] or m[3])); v = None if v and m[3] and v[0] != 'sp' else v
            elif ORI.match(t):
                m = ORI.match(t); to = int(m[1]); x = st.get(int(m[2]))
                if x and x[0] == 'k': v = ('k', x[1] | int(m[3], 16))
            elif ADDR.match(t):
                m = ADDR.match(t); to = int(m[1]); x = st.get(int(m[2])); y = st.get(int(m[3]))
                if x and y and 'in' not in (x[0], y[0]) and (x[0], y[0]) != ('sp', 'sp'): v = ('sp' if 'sp' in (x[0], y[0]) else 'k', x[1] + y[1])
            elif CHAIN.match(t): to = int(CHAIN.match(t)[1]); v = ('sp', 0)
            elif TOLR.match(t): to = LR; v = st.get(int(TOLR.match(t)[1])); v = v if v == ('in', LR) else None
            elif FROMLR.match(t): to = int(FROMLR.match(t)[1]); v = st.get(LR)
            elif FROMCR.match(t) and all(st.get(C + i) for i in (2, 3, 4)): to = int(FROMCR.match(t)[1]); v = ('in', C)
        for r in each(o.d): st.pop(r, None)
        if v: st[to] = v
    n = len(f.bl); at = [None] * n; at[0] = {r: ('in', r) for r in each(NONVOL | 1 << LR)}; at[0][1] = ('sp', 0)
    work = collections.deque([0]); inq = {0}
    while work:
        i = work.popleft(); inq.discard(i); st = dict(at[i])
        for o in f.bl[i].ops: step(o, st)
        for s in f.bl[i].succ:
            a = at[s]
            if a is None: new = dict(st)
            else:
                new = {r: v for r, v in a.items() if st.get(r) == v}
                if len(new) == len(a): continue
            at[s] = new
            if s not in inq: inq.add(s); work.append(s)
    return at, step

def lives(f):
    """registers somebody may still read, per block; everything a call or return could look at counts"""
    n = len(f.bl); live = [0] * n; prev = [[] for _ in range(n)]
    every = ABI_ARGS | ABI_RET | bits(G, 0, 11, 12) | 1 << CTR
    for i, b in enumerate(f.bl):
        for s in b.succ: prev[s].append(i)
    q = collections.deque(range(n - 1, -1, -1)); inq = set(q)
    while q:
        i = q.popleft(); inq.discard(i); x = 0; b = f.bl[i]
        for s in b.succ: x |= live[s]
        for o in reversed(b.ops):
            if o.k == 's': x = (x & ~o.d) | o.u
            elif o.k == 'goto': x |= o.u
            elif o.k == 'trap': x = 0
            else: x = (x & ~(VOL if o.k in ('call', 'icall', 'sys') else 0)) | every | o.u
        if x != live[i]:
            live[i] = x
            for p in prev[i]:
                if p not in inq: inq.add(p); q.append(p)
    return live

def frame(f):
    """private stack slots -> local variables; drops register saves"""
    f.slots = {}; f.sp0 = False
    at, step = track(f); live = lives(f); acc = []; esc = [1 << 30]; f.chain = []; used = set(); copies = []
    def leak(off): esc[0] = min(esc[0], off)
    f.lost = 0
    for i, b in enumerate(f.bl):
        if at[i] is None: continue
        st = dict(at[i])
        for j, o in enumerate(b.ops):
            if o.k == 's':
                t = o.t
                for r in each(o.u & (1 << 32) - 1):
                    x = st.get(r)
                    if x in (('in', LR), ('in', C)) and not (TOLR.match(t) or COPY.match(t) or TOCR.match(t)) and not ('vm_write' in t and st.get(NUM[(STORED.search(t) or ('', 'r1'))[1]]) == x and not (o.u >> r & 1 and re.search(r'\(r%d\b' % r, t.split(',')[0]))): used.add(x[1])
                if FROMLR.match(t) and st.get(LR) == ('in', LR): copies.append((o, LR))
                elif FROMCR.match(t): copies.append((o, C))
                sp = [r for r in each(o.u & (1 << 32) - 1) if st.get(r, ('',))[0] == 'sp']
                if 'ctx->gpr[1] = r1' in t and st.get(1): leak(st[1][1])
                if sp or o.u & R1:
                    m = ADJ.match(t)
                    if m: o.x = ('adj', int(m[2], 0))
                    elif CHAIN.match(t): f.chain.append((i, j)); o.x = ('chain',)
                    elif VMEM.match(t):
                        m = VMEM.match(t); a = [st.get(int(r)) for r in (m[1], m[2]) if r]
                        if all(a) and all(x[0] != 'in' for x in a): acc.append((sum(x[1] for x in a), 16, m[3] == 'ld', i, j, m[4], None, m[3] == 'st' and st.get(NUM[m[4]])))
                        else:
                            for r in sp: leak(st[r][1])
                    elif VELE.match(t):
                        m = VELE.match(t); a = [st.get(int(r)) for r in (m[1], m[2]) if r]
                        if all(a) and all(x[0] != 'in' for x in a): acc.append((sum(x[1] for x in a), int(m[3]) + 1, None, i, j, None, None, None))
                        else:
                            for r in sp: leak(st[r][1])
                    else:
                        rest = t
                        for m in reversed(list(MEM.finditer(t))):
                            if m[3]: a = [st.get(int(m[3])), st.get(int(m[4]))]; k = 0
                            else: a = [st.get(int(m[5]))]; k = int(m[6] or '0', 0)
                            if not any(x and x[0] == 'sp' for x in a): continue
                            if all(a) and all(x[0] != 'in' for x in a):
                                val = None
                                if m[1] == 'write':
                                    q = FSTORE.match(t)
                                    if q: val = st.get(NUM[q[1]])
                                    else:
                                        q = STORED.search(t); val = st.get(NUM[q[1]]) if q else None
                                acc.append((k + sum(x[1] for x in a), int(m[2]) // 8, m[1] == 'read', i, j, None, (m.start(), m.end()), val))
                            else:
                                for x in a:
                                    if x and x[0] == 'sp': leak(x[1])
                            rest = rest[:m.start()] + rest[m.end():]
                        o2 = {int(r) for r in GREG.findall(rest)}
                        if not (COPY.match(t) or ADDI.match(t) or ADDR.match(t)):
                            for r in sp:
                                if r in o2: leak(st[r][1])
                        else:
                            s2 = dict(st); step(o, s2); d = (o.d & -o.d).bit_length() - 1
                            if s2.get(d, ('',))[0] != 'sp':
                                for r in sp: leak(st[r][1])
            elif o.k != 'goto':
                for r in each(VOL & (1 << 32) - 1):
                    if st.get(r, ('',))[0] == 'sp': leak(st[r][1])
            step(o, st)
        for s in b.succ:
            for r, v in st.items():
                if v[0] == 'sp' and r > 1 and at[s].get(r) != v and live[s] >> r & 1: leak(v[1])
        if 1 not in st: f.lost = 1
    f.esc = esc[0]
    for o, x in copies:                          # a return address or condition register nobody looks at, only saved
        if x not in used and not (x == LR and f.a in KEEPLR): o.t = '%s = 0;' % name((o.d & -o.d).bit_length() - 1); o.u = 0
    by = {}
    for x in acc: by.setdefault((x[0], x[1]), []).append(x)
    keys = sorted(by); bad = {k for k in keys if any(x[2] is None for x in by[k])}
    for p, (o1, s1) in enumerate(keys):
        for o2, s2 in keys[p + 1:]:
            if o2 >= o1 + 16: break
            if o2 < o1 + s1: bad.add((o1, s1)); bad.add((o2, s2))
    lim = f.esc                                  # what touches the lowest handed out address may be the same array
    for o1, s1 in reversed(keys):
        if o1 < lim <= o1 + s1 + 15: lim = o1
    for key, xs in by.items():
        off, size = key
        if key in bad: continue
        loads = [x for x in xs if x[2]]; stores = [x for x in xs if not x[2]]
        v = stores[0][7] if len(stores) == 1 else None
        if v and v[0] == 'in':
            ok = True
            for x in loads:
                d = f.bl[x[3]].ops[x[4]].d
                if d >> v[1] & 1 and d == 1 << v[1] and v[1] not in (LR, C): continue
                if v[1] in (LR, C) and not d & (FIXED | R1): continue
                ok = False
            if ok and not (v[1] == LR and f.a in KEEPLR): f.slots[key] = ('save', stores, loads); continue
            if v[1] == LR and f.a in KEEPLR: continue
        if loads and off + size <= lim and off < 0: f.slots[key] = ('var', stores, loads)

def slotname(off): return 's%s%X' % ('m' if off < 0 else 'p', abs(off))

def apply_frame(f):
    f.vars = {}
    edits = collections.defaultdict(list)
    for (off, size), s in f.slots.items():
        n = slotname(off)
        if s[0] == 'save':
            for x in s[1]: o = f.bl[x[3]].ops[x[4]]; o.t = ''; o.u = o.d = 0
            for x in s[2]:
                # the caller's value: this function no longer touches it
                o = f.bl[x[3]].ops[x[4]]; d = o.d if s[1][0][7][1] in (LR, C) else 0; o.t = ''; o.u = 0; o.d = d
                for r in each(d): o.t += '%s = %s; ' % (name(r), '{}' if ctype(r) == 'ppu_vr' else '0')
            continue
        f.vars[n] = size
        for x in s[1] + s[2]:
            o = f.bl[x[3]].ops[x[4]]
            if size == 16: o.t = '%s = %s;' % ((x[5], n) if x[2] else (n, x[5])); o.u, o.d = defuse(o.t)
            else: edits[x[3], x[4]].append((x[6], n, x[2], size))
    for (i, j), e in edits.items():
        o = f.bl[i].ops[j]
        for (a, b), n, rd, size in sorted(e, reverse=True):
            if rd: o.t = o.t[:a] + n + o.t[b + 1:]
            else: o.t = o.t[:a] + '%s = (uint%d_t)(' % (n, size * 8) + o.t[b + 1:].lstrip()
        o.u, o.d = defuse(o.t)
    for b in f.bl:
        for o in b.ops:
            if o.k == 's' and isinstance(o.x, tuple):
                if o.x[0] == 'adj': o.t = 'r1 += %d;' % o.x[1]; o.u = o.d = R1
                elif o.x[0] == 'chain': f.sp0 = True; o.t = re.sub(r'=.*', '= sp0;', o.t); o.u = 0
                elif o.x[0] == 'cs': o.t = ''; o.u = 0           # register restores: nothing to restore
                elif o.x[0] == 'uncs': o.t = ''; o.d = 0

def flow(f):
    for b in f.bl:
        u = d = 0
        for o in b.ops:
            u |= o.u & ~d
            if o.t == '1' or o.k not in ('ret', 'jmp', 'goto'): d |= o.d
            elif o.d: d |= o.d
        b.use = u; b.df = d

def prep(job):
    """everything about one function that does not depend on the others"""
    a, raw, real, toc = job
    f = build(a, raw, real); f.toc = toc
    text = [o for b in f.bl for o in b.ops if o.k == 's']
    for o in text:
        if o.t in ('r2 = vm_read64(r1 + 0x28);', 'vm_write64(r1 + 0x28, r2);'):
            if o.t[0] == 'r': o.t = 'r2 = TOC;'; o.u = 0
            else: o.t = ''; o.u = 0
    if a == BACKTRACE:                           # one entry, address 0
        b = Block(); b.lab = (a, 0); f.bl = [b]
        b.ops = [Op('s', 'vm_write32(r3 + 0x0, 0);', 8, 0), Op('s', 'r3 = 1;', 0, 8), Op('ret', '1')]
    frame(f); apply_frame(f)
    for b in f.bl:                               # the return address a system call sees: of the last call in the block, else what lr holds
        last = None
        for o in b.ops:
            if o.k in ('call', 'icall'): last = o.x
            elif o.k == 'sys':
                o.x = last or 'lr'
                if not last: o.u |= 1 << LR
                for r in EXPOSE_SYS.get(a, ()): o.u |= 1 << r
    f.track = 0
    for b in f.bl:
        for o in b.ops:
            f.track |= o.u | o.d | (ABI_RET if o.k in ('call', 'icall', 'sys') else 0); o.pure = o.k == 's' and o.d and not PURE.search(o.t)
    del f.slots
    return f

def prep_many(jobs): return [prep(j) for j in jobs]

# ---- what every function takes and gives back ---------------------------------------------------
def solve(fn, kind, taken, log):
    """P: parameters, K: arguments that only pass through ctx, D: results, M: volatile registers it may change"""
    callers = collections.defaultdict(set)
    for a, f in fn.items():
        f.P = f.H = f.K = f.D = f.M = 0; f.calls = set()
        for b in f.bl:
            for o in b.ops:
                if o.k in ('call', 'jmp') and o.to in fn: callers[o.to].add(a); f.calls.add(o.to)
                elif o.k == 'switch':
                    for v, i, w in o.x:
                        if w in fn: callers[w].add(a); f.calls.add(w)
    # M first
    q = collections.deque(fn); inq = set(fn)
    while q:
        a = q.popleft(); inq.discard(a); f = fn[a]; m = 0
        for b in f.bl:
            for o in b.ops:
                m |= o.d & VOL
                if o.k in ('call', 'jmp'): m |= fn[o.to].M if o.to in fn else VOL
                elif o.k in ('icall', 'sys', 'ijmp', 'hle'): m |= VOL
                elif o.k == 'switch': m |= VOL
        if m != f.M:
            f.M = m
            for c in callers[a]:
                if c not in inq: inq.add(c); q.append(c)
    IND = ABI_RET; taken_f = [a for a in fn if a in taken]
    for a in taken_f: fn[a].D = IND & fn[a].M
    for f in fn.values():
        n = len(f.bl); f.pred = [[] for _ in range(n)]
        for i, b in enumerate(f.bl):
            b.live = 0
            for s in b.succ: f.pred[s].append(i)
        # which arguments may hold something at each block: since entry, or handed back by the last call
        may = [0] * n; may[0] = ABI_ARGS & f.track; w = [0]; first = {0}
        while w:
            i = w.pop(); x = may[i]
            for o in f.bl[i].ops:
                if o.k in ('call', 'icall', 'sys'): x = ABI_RET & ABI_ARGS
                elif o.k == 's': x |= o.d & ABI_ARGS
            for s in f.bl[i].succ:
                if s not in first or x & ~may[s]: first.add(s); may[s] |= x; w.append(s)
        f.may = may
    q = collections.deque(fn); inq = set(fn); rounds = 0; odd_after = {}
    def put(a):
        if a not in inq: inq.add(a); q.append(a)
    while q:
        a = q.popleft(); inq.discard(a); f = fn[a]; rounds += 1
        live, hard, carry = liveness(f, fn)
        sp = R1 if f.sp0 else 0; H = hard[0] & ~(1 << 13) & ~NONVOL | sp; P = (live[0] & ~NONVOL | sp) & ~(0 if f.toc is None else 1 << 2) & ~(1 << 13); K = carry[0] & ~f.track & ~f.P & ~P
        # results wanted from what it calls
        for i, b in enumerate(f.bl):
            x = 0
            for s in b.succ: x |= live[s]
            for o in reversed(b.ops):
                if o.k == 'call' and o.to in fn or o.k in ('jmp',) and o.to in fn:
                    g = fn[o.to]; want = (x if o.k == 'call' else f.D) & g.M & ABI_RET
                    if o.k == 'call' and x & g.M & VOL & ~ABI_RET & ~(1 << LR): odd_after[a, o.to] = x & g.M & VOL & ~ABI_RET & ~(1 << LR)
                    elif o.k == 'call': odd_after.pop((a, o.to), None)
                    if want & ~g.D: g.D |= want; put(o.to)
                elif o.k == 'switch':
                    for v, j, w in o.x:
                        if w in fn and f.D & fn[w].M & ~fn[w].D: fn[w].D |= f.D & fn[w].M; put(w)
                elif o.k == 'icall':
                    new = x & VOL & ~IND & ~(1 << LR)
                    if new: f.oddret = new
                x = back(f, fn, o, x)
        if P & ~f.P or K & ~f.K or H & ~f.H:
            f.P |= P; f.K |= K; f.H |= H
            for c in callers[a]: put(c)
    f = None
    for f in fn.values(): f.live, f.hard, f.carry = liveness(f, fn)
    odd_after = {}; odd_ind = {}                 # only what the caller's own statements read
    def own(f, o, x):
        if o.k in ('call', 'icall', 'sys'): return x & ~VOL
        if o.k in ('jmp', 'ijmp', 'hle', 'switch'): return x if o.k == 'switch' or o.k == 'jmp' and o.t != '1' else 0
        return backh(f, fn, o, x) if o.k != 'ret' else (0 if o.t == '1' else x)
    for a, f in fn.items():
        n = len(f.bl); hv = [0] * n; q = collections.deque(range(n)); inq = set(q)
        while q:
            i = q.pop(); inq.discard(i); h = 0
            for s in f.bl[i].succ: h |= hv[s]
            for o in reversed(f.bl[i].ops):
                m = h & VOL & ~ABI_RET & ~(1 << LR)
                if m and o.k == 'call' and o.to in fn:
                    if m & fn[o.to].M: odd_after[a, o.to] = m & fn[o.to].M
                elif m and o.k in ('call', 'icall', 'sys'): odd_ind[a, o.to or o.k] = m
                h = own(f, o, h)
            if h != hv[i]:
                hv[i] = h
                for p in f.pred[i]:
                    if p not in inq: inq.add(p); q.append(p)
    log.append('%d outside calls after which the caller computes with more than results: %s' % (len(odd_ind), ['%X>%s %s' % (a, b if isinstance(b, str) else '%X' % b, ' '.join(name(r) for r in each(m))) for (a, b), m in list(odd_ind.items())[:150]]))
    log.append('%d rounds' % rounds)
    log.append('%d calls after which the caller reads more than results: %s' % (len(odd_after), ['%X>%X %s' % (a, b, ' '.join(name(r) for r in each(m))) for (a, b), m in list(odd_after.items())[:150]]))
    odd = [f for f in fn.values() if getattr(f, 'oddret', 0)]
    log.append('%d functions seem to read more than results after an indirect call: %s' % (len(odd), ['%X: %s' % (f.a, ' '.join(name(r) for r in each(f.oddret))) for f in odd[:12]]))

UNK = ('icall', 'sys', 'ijmp', 'hle')
def args_of(f, o, may):
    """registers handed over in ctx to code outside, at this point"""
    return ABI_ARGS & f.track & may | (bits(G, 11) if o.k == 'sys' else 0)

def takes(g, o):
    """what a converted function wants: soft ones (only passed on to outside code) when they may be set"""
    return g.H | (g.P & o.x2)

def back(f, fn, o, x):
    """liveness before o, given after"""
    k = o.k
    if k == 's': return x if o.pure and not o.d & x else (x & ~o.d) | o.u
    if k == 'goto': return x | o.u
    if k == 'trap': return 0
    if k == 'ret': return (f.D if o.t == '1' else x | f.D) | o.u
    if k == 'call' and o.to in fn:
        g = fn[o.to]; return (x & ~(g.D & VOL) & ~(1 << LR)) | (takes(g, o) & ~(1 << LR)) | (g.K & f.track & o.x2) | R1 & g.P
    if k == 'jmp' and o.to in fn:
        g = fn[o.to]; return (0 if o.t == '1' else x) | (f.D & ~g.M) | takes(g, o) | (g.K & f.track & o.x2) | o.u | R1 & g.P
    if k in ('call', 'icall', 'sys'): return (x & ~VOL) | args_of(f, o, o.x2) | o.u | R1
    if k in ('jmp', 'ijmp', 'hle'): return (x if o.t not in ('', '1') and k == 'jmp' else 0) | args_of(f, o, o.x2) | o.u | R1
    if k == 'switch':
        x |= args_of(f, o, o.x2) | o.u | R1
        for v, i, w in o.x:
            if w in fn: x |= takes(fn[w], o) | f.D & ~fn[w].M | fn[w].K & f.track & o.x2
        return x
    raise ValueError(k)

def backh(f, fn, o, x):
    """the same without what is only passed on"""
    k = o.k
    if k == 's': return x if o.pure and not o.d & x else (x & ~o.d) | o.u
    if k == 'goto': return x | o.u
    if k == 'trap': return 0
    if k == 'ret': return (f.D if o.t == '1' else x | f.D) | o.u
    if k == 'call' and o.to in fn: g = fn[o.to]; return (x & ~(g.D & VOL) & ~(1 << LR)) | g.H & ~(1 << LR) | R1 & g.P
    if k == 'jmp' and o.to in fn: g = fn[o.to]; return (0 if o.t == '1' else x) | (f.D & ~g.M) | g.H | o.u | R1 & g.P
    if k in ('call', 'icall', 'sys'): return (x & ~VOL) | o.u | R1
    if k in ('jmp', 'ijmp', 'hle'): return (x if o.t not in ('', '1') and k == 'jmp' else 0) | o.u | R1
    x |= o.u | R1
    for v, i, w in o.x:
        if w in fn: x |= fn[w].H | f.D & ~fn[w].M
    return x

def backk(f, fn, o, x):
    """the same for arguments that stay in ctx"""
    k = o.k
    if k == 'trap': return 0
    if k == 'call' and o.to in fn: return (fn[o.to].K | fn[o.to].P & ABI_ARGS) & ~f.track
    if k in ('call', 'icall', 'sys'): return ABI_ARGS & ~f.track
    if k in ('jmp', 'ijmp', 'hle', 'switch'):
        g = (fn[o.to].K | fn[o.to].P & ABI_ARGS if o.to in fn else ABI_ARGS) & ~f.track
        return x | g if k == 'jmp' and o.t != '1' else g
    return x

def liveness(f, fn):
    n = len(f.bl); live = [0] * n; hard = [0] * n; carry = [0] * n
    if not hasattr(f, 'marked'):
        f.marked = True
        for i, b in enumerate(f.bl):            # x2: arguments that may be set just before each call
            x = f.may[i]
            for o in b.ops:
                if o.k == 's': x |= o.d & ABI_ARGS
                else:
                    o.x2 = x
                    if o.k in ('call', 'icall', 'sys'): x = ABI_RET & ABI_ARGS
    q = collections.deque(range(n - 1, -1, -1)); inq = set(q); seen = [False] * n
    while q:
        i = q.popleft(); inq.discard(i); x = y = h = 0; b = f.bl[i]
        for s in b.succ: x |= live[s]; y |= carry[s]; h |= hard[s]
        for o in reversed(b.ops): x = back(f, fn, o, x); y = backk(f, fn, o, y); h = backh(f, fn, o, h)
        if x != live[i] or y != carry[i] or h != hard[i]:
            live[i] = x; carry[i] = y; hard[i] = h
            for p in f.pred[i]:
                if p not in inq: inq.add(p); q.append(p)
    return live, hard, carry


# ---- writing it ----------------------------------------------------------------------------------
ORDER = [3] + [F + 1, V + 2] + [r for r in range(107) if r not in (3, F + 1, V + 2)]
def results(D):
    r = [x for x in ORDER if D >> x & 1]
    return (r[0] if r else None), r[1:]
def params(P): return [1] * bool(P & R1) + [r for r in each(P & ~R1)]
def out(r):    # a second result, through ctx
    return slot(r) or ('ctx->ctr' if r == CTR else 'ctx->xer' if r == XER else 'ctx->lr' if r == LR else 'ppu_cr_out[%d]' % (r - C))

def proto(f):
    p, x = results(f.D)
    return '%s PPU_NF n_%08X(%s)' % (ctype(p) if p is not None else 'void', f.a, ', '.join(['ppu_context* ctx'] + ['%s %s' % (ctype(r), name(r)) for r in params(f.P)]))

def callout(f, fn, o, x, lines, ind):
    """statements for a call to a converted function; x = live after"""
    g = fn[o.to]
    for r in each(g.K & f.track & o.x2): lines.append('%s = %s;' % (slot(r), name(r)))
    ar = ', '.join(['ctx'] + [('0x%XULL' % o.x if r == LR and o.k == 'call' else slot(r) if 1 << r & ABI_ARGS & ~f.track & ~f.P else name(r)) for r in params(g.P)])
    p, more = results(g.D); c = '%s_%08X(%s);' % ('tn' if TEST else 'n', g.a, ar)
    if p is not None and x >> p & 1: c = '%s = %s' % (name(p), c)
    lines.append(c)
    for r in more:
        if x >> r & 1: lines.append('%s = %s;' % (name(r), out(r)))

HEADER = '''
#ifndef PPU_NF
#define PPU_NF __regcall
#define PPU_HUGE __attribute__((optnone, noinline))
#endif
static inline uint32_t ppu_cr_s(int64_t a, int64_t b) { return a < b ? 8u : a > b ? 4u : 2u; }
/* regen_ppu.py CELLS: all but the last entry of the search through the grid cells already done; 1 if the cell is there */
static __attribute__((noinline)) uint32_t ppu_cells_seen(uint64_t at, uint64_t cell, int n)
{
    const uint32_t* list = (const uint32_t*)(vm_base + (uint32_t)at); const uint32_t c = __builtin_bswap32((uint32_t)cell); uint32_t hit = 0;
    for (int i = 0; i < n; i++) hit |= (uint32_t)(list[i] == c);
    return hit;
}
'''

def outside(f, o, call, x, lines, lr=None):
    """a call to anything else: arguments and stack pointer go through ctx"""
    lines.append('ctx->gpr[1] = r1;')
    for r in each(args_of(f, o, o.x2)): lines.append('%s = %s;' % (slot(r), name(r)))
    if o.u >> CTR & 1: lines.append('ctx->ctr = ctr;')
    lines.append('ctx->gpr[2] = r2;')
    if lr: lines.append('ctx->lr = %s;' % (lr if isinstance(lr, str) else '0x%X' % lr))
    lines.append(call)
    for r in each(x & VOL & ~(1 << LR)): lines.append('%s = %s;' % (name(r), slot(r) or '0'))

def ret(f, lines):
    p, more = results(f.D)
    for r in more: lines.append('%s = %s;' % (out(r), name(r)))
    lines.append('return %s;' % name(p) if p is not None else 'return;')

def emit(f, fn, hle):
    L = [proto(f) + ' {', '    PPU_MM_SNAP']
    used = 0; body = []; tgt = set()
    for b in f.bl:
        for o in b.ops:
            if o.k == 'goto': tgt.add(o.to)
            elif o.k == 'switch': tgt |= {i for v, i, w in o.x if i is not None}
    for i, b in enumerate(f.bl):
        x = 0
        for s in b.succ: x |= f.live[s]
        after = []
        for o in reversed(b.ops): after.append(x); x = back(f, fn, o, x)
        after.reverse()
        if i in tgt: body.append('L%d:;' % i)
        if TEST and b.lab and b.lab[1]: body.append('TICK(0x%Xu);' % b.lab[1])
        for o, x in zip(b.ops, after):
            k = o.k; ln = []; c = o.t if k in ('goto', 'ret', 'jmp') else '1'
            if k == 's':
                if o.t: ln.append(o.t)
            elif k == 'goto': ln.append('goto L%d;' % o.to)
            elif k == 'ret': ret(f, ln)
            elif k == 'trap': ln.append('__builtin_trap();')
            elif k == 'call':
                if o.to in fn: callout(f, fn, o, x, ln, 0)
                elif o.to in hle: outside(f, o, hle[o.to], x, ln, o.x)
                else: outside(f, o, 'func_%08X(ctx); DRAIN_TRAMPOLINE(ctx);' % o.to, x, ln, o.x)
                if x >> LR & 1: ln.append('lr = 0x%XULL;' % o.x)
            elif k == 'icall':
                outside(f, o, 'ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);', x, ln, o.x)
                if x >> LR & 1: ln.append('lr = 0x%XULL;' % o.x)
            elif k == 'sys':
                for r in EXPOSE_SYS.get(f.a, ()): ln.append('ctx->gpr[%d] = r%d;' % (r, r))
                outside(f, o, 'lv2_syscall(ctx);', x, ln, o.x)
            elif k == 'jmp':
                if o.to in fn: callout(f, fn, o, f.D & fn[o.to].M, ln, 0)
                elif o.to in hle: outside(f, o, hle[o.to], f.D, ln)
                else: outside(f, o, 'func_%08X(ctx); DRAIN_TRAMPOLINE(ctx);' % o.to, f.D, ln)
                ret(f, ln)
            elif k in ('ijmp', 'hle'):
                outside(f, o, 'ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);' if k == 'ijmp' else o.t, f.D, ln); ret(f, ln)
            elif k == 'switch':
                ln.append('switch ((uint32_t)ctr) {')
                for v, j, w in o.x:
                    if w is None: ln.append('case 0x%Xu: goto L%d;' % (v, j)); continue
                    q = Op('jmp', '1', to=w); q.x2 = o.x2; z = []
                    if w in fn: callout(f, fn, q, f.D & fn[w].M, z, 0)
                    else: outside(f, q, 'func_%08X(ctx); DRAIN_TRAMPOLINE(ctx);' % w, f.D, z)
                    ret(f, z); ln.append('case 0x%Xu: { %s }' % (v, ' '.join(z)))
                ln.append('default: {'); outside(f, o, 'ps3_indirect_call(ctx); DRAIN_TRAMPOLINE(ctx);', f.D, ln); ret(f, ln); ln.append('} }')
            if c != '1': ln = ['if (%s) { %s }' % (c, ' '.join(ln))] if k != 'goto' and k != 'ret' or len(ln) > 1 else ['if (%s) %s' % (c, ln[0])]
            body += ln
    text = '\n'.join(body); have = set(WORD.findall(text)); ps = {name(r) for r in params(f.P)}
    dec = collections.defaultdict(list)
    for w in sorted(have - ps, key=lambda w: NUM[w]):
        r = NUM[w]
        if r == 2: continue
        dec[ctype(r)].append('%s = %s' % (w, '{}' if ctype(r) == 'ppu_vr' else 'ctx->gpr[13]' if r == 13 else '0'))
    if 'r2' in have or 'TOC' in text:
        if f.toc is not None: L.append('    const uint64_t TOC = 0x%X; (void)TOC;' % f.toc)
        elif 'r2' not in ps: L.append('    const uint64_t TOC = ctx->gpr[2];')
        elif 'TOC' in text: L.append('    const uint64_t TOC = r2;')
        if 'r2' in have and 'r2' not in ps: dec['uint64_t'].append('r2 = TOC')
    if re.search(r'\bsp0\b', text): L.append('    const uint64_t sp0 = r1;')
    if re.search(r'\bhk\b', text): L.append('    int hk = 0;')
    if len(body) > HUGE: L[0] = 'PPU_HUGE ' + L[0]
    for n, size in f.vars.items(): dec['ppu_vr' if size == 16 else 'uint%d_t' % (size * 8)].append('%s = %s' % (n, '{}' if size == 16 else '0'))
    for t, v in dec.items(): L.append('    %s %s;' % (t, ', '.join(v)))
    L += ['    ' + t for t in body]
    if not body or not re.search(r'(return\b.*;|\})$', body[-1]) or body[-1].startswith('if '): L.append('    __builtin_unreachable();')
    L.append('}')
    if f.a in f.wrapped or TEST:
        p, more = results(f.D)
        c = 'n_%08X(%s);' % (f.a, ', '.join(['ctx'] + [slot(r) or ('ctx->ctr' if r == CTR else 'ctx->lr' if r == LR else '0') for r in params(f.P)]))
        L.append('void ' + ('w' if TEST else 'func') + '_%08X(ppu_context* ctx) { const uint64_t sp = ctx->gpr[1], toc = ctx->gpr[2]; %s%s ctx->gpr[1] = sp; ctx->gpr[2] = toc; }' % (f.a, '%s = ' % out(p) if p is not None else '', c))
    return L

def opds(elf, J):
    """addresses of functions some data word points at"""
    import struct
    d = open(elf, 'rb').read(); off, = struct.unpack('>Q', d[32:40]); n, = struct.unpack('>H', d[56:58]); words = set(); segs = []
    byopd = {int(e['opd'], 16): int(e['start'], 16) for e in J if e.get('opd')}; lo, hi = min(byopd), max(byopd) + 8
    for i in range(n):
        t, fl, o, v, p, fs, ms, al = struct.unpack('>IIQQQQQQ', d[off + 56 * i:off + 56 * i + 56])
        if t != 1: continue
        k = fs // 4; ws = struct.unpack('>%dI' % k, d[o:o + 4 * k])
        for j, w in enumerate(ws):
            if lo <= w < hi and not lo <= v + 4 * j < hi: words.add(w)
        segs.append((v, d[o:o + fs]))
    # a descriptor's own words count when something else in the table range is a plain pointer: keep every known one
    return {byopd[w] for w in words if w in byopd}, segs

def main(src, functions, elf, dst, extern):
    J = json.load(open(functions)); log = []
    files = sorted(glob.glob(os.path.join(src, 'ppu_recomp_*.cpp')))
    roots = [int(e['start'], 16) for e in J if int(e['start'], 16) < CODE_END]
    tocs = {int(e['start'], 16): int(e['toc'], 16) for e in J}
    raw = {}
    with ProcessPoolExecutor(max(1, min(12, (os.cpu_count() or 2) - 1))) as ex:
        at = {}
        EXT.clear()
        for path, xs, ext in ex.map(index, files):
            EXT.update(ext)
            for a, o in xs: at.setdefault(a, (path, o))
        todo = set(roots); called = set(roots)
        while todo:
            by = collections.defaultdict(list)
            for a in todo:
                if a in at: by[at[a][0]].append((a, at[a][1]))
            jobs = [(p, v[i:i + 400]) for p, v in by.items() for i in range(0, len(v), 400)]
            new = set()
            for r in ex.map(load, jobs): raw.update(r); new |= set(r)
            todo = set()
            for a in new:
                r = raw[a]
                if r[0] == 'n':
                    for lab, ops in r[1]:
                        for k, t, u, d, to, x in ops:
                            if k == 'call': called.add(to); todo.add(to)
                            elif k == 'jmp': todo.add(to)
                            elif k == 'switch': todo |= {w for v, w, loc in x if not loc}
                else:
                    for t in (r[1] if r[2] is None else [t for lab, st in r[2] for t in st]): todo |= {int(w, 16) for w in CALLED.findall(t)}
            todo -= set(raw)
        miss = [a for a in called if a not in raw]
        glue = {}; move = {}
        for a, r in raw.items():
            if r[0] != 'n' or len(r[1]) != 1: continue
            ops = r[1][0][1]
            if ops and ops[-1][0] == 'jmp' and ops[-1][1] == '1' and len(ops) > 1 and ops[0][1] == 'vm_write64(r1 + 0x28, r2);' and all(GLUE.match(o[1]) for o in ops[1:-1]):
                glue[a] = ops[-1][4]; k = 0
                for o in ops[1:-1]:
                    m = GLUEK.search(o[1]); v = int(m[1] or m[2], 0); v = v << 16 if m[1] else v; k += v - (1 << 32) if v >= 1 << 31 else v
                move[a] = k
        for a in glue:
            while glue[a] in glue: move[a] += move[glue[a]]; glue[a] = glue[glue[a]]
        via = {}; called |= set(glue.values())       # what a stub leads to is a function of its own
        for a, r in raw.items():
            if r[0] == 'n' and a not in glue:
                for lab, ops in r[1]:
                    for o in ops:
                        if o[0] in ('call', 'jmp') and o[4] in glue: via[a, glue[o[4]]] = move[o[4]]
                raw[a] = ('n', [(lab, [(k, t, u, d, glue.get(to, to) if k in ('call', 'jmp') else to, x) for k, t, u, d, to, x in ops]) for lab, ops in r[1]])
        print('%d linker stubs' % len(glue))
        # functions that never come back (std::terminate, throw, thread loops): nothing after a call to one is reached
        def comes_back(a, no):
            bl = raw[a][1]; ix = {lab: i for i, (lab, ops) in enumerate(bl) if lab is not None}; seen = set(); w = [0]; out = set()
            while w:
                i = w.pop()
                if i in seen or i >= len(bl): continue
                seen.add(i); end = False
                for k, t, u, d, to, x in bl[i][1]:
                    if k == 'goto': w.append(ix[to]); end = t == '1'
                    elif k in ('ret', 'ijmp', 'hle'): return True
                    elif k == 'jmp': out.add(to); end = t == '1'
                    elif k == 'switch': return True
                    elif k == 'call' and to in no: end = True
                    if end: break
                if not end:
                    if i + 1 == len(bl): return True
                    w.append(i + 1)
            return any(b not in no for b in out)
        never = set(NEVER)
        while True:
            new = {a for a, r in raw.items() if a not in never and r[0] == 'n' and not comes_back(a, never)}
            if not new: break
            never |= new
        for a, r in raw.items():
            if r[0] != 'n' or not any(o[0] == 'call' and o[4] in never for lab, ops in r[1] for o in ops): continue
            bl = []
            for lab, ops in r[1]:
                j = next((j for j, o in enumerate(ops) if o[0] == 'call' and o[4] in never), None)
                bl.append((lab, ops if j is None else ops[:j + 1] + [('trap', '1', 0, 0, None, None)]))
            raw[a] = ('n', bl)
        print('%d functions never return: %s' % (len(never), ' '.join('%X' % a for a in sorted(never)[:60])))
        hle = {a: r[1][0][1][0][1] for a, r in raw.items() if r[0] == 'n' and len(r[1]) == 1 and len(r[1][0][1]) == 1 and r[1][0][1][0][0] == 'hle'}
        old = {a for a, r in raw.items() if r[0] == 'old'}
        print('%d reachable, %d called, %d import stubs, %d kept in the old form, missing %s' % (len(raw), len(called), len(hle), len(old), miss[:4]))
        why = collections.Counter(re.sub(r'\d+', '#', raw[a][3])[:100] for a in old)
        # the old ones and what they jump to
        keep = {}; w = list(old); wrap = set(extern)
        while w:
            a = w.pop()
            if a in keep: continue
            ls, bl = body(*at[a]); t = []
            if bl is None: t = ls
            else:
                for lab, st in bl:
                    if lab is not None: t.append('loc_%08X:;' % lab)
                    t += st
            keep[a] = t
            for x in t:
                for m in CALLED.findall(x):
                    b = int(m, 16)
                    if b in called and b not in glue and b not in hle: wrap.add(b)
                    else: w.append(b)
        real = called | hle.keys()
        natives = sorted(a for a in called if a in raw and raw[a][0] == 'n' and a not in hle and a not in glue)
        assert not keep.keys() & set(natives)
        # table pointer of functions without a descriptor: that of who calls them
        q = [a for a in natives if a in tocs]
        def reach(a):
            s = {}; w = [a]; seen = set()
            while w:
                p = w.pop()
                if p in seen or raw[p][0] != 'n': continue
                seen.add(p)
                for lab, ops in raw[p][1]:
                    for k, t, u, d, to, x in ops:
                        for b in ([to] if k in ('call', 'jmp') else [q for v, q, loc in x if not loc] if k == 'switch' else []):
                            if b in real or raw[b][0] == 'old': s[b] = via.get((p, b), 0)
                            else: w.append(b)
            return s, seen
        info = {a: reach(a) for a in natives}; clash = {}
        # each table serves one stretch of addresses; between two stretches ask the callers
        desc = sorted(tocs); own = dict(tocs); tocs = {a: own[a] for a in natives if a in own}; unsure = set(); live = set()
        for a in natives:
            if a in tocs: continue
            i = bisect.bisect_left(desc, a); lo, hi = own[desc[max(i - 1, 0)]], own[desc[min(i, len(desc) - 1)]]
            if lo == hi: tocs[a] = lo
            else: unsure.add(a)
        q = [a for a in natives if a in own or a in wrap]
        while q:                                 # and drop what only unreachable code calls
            a = q.pop()
            if a in live: continue
            live.add(a)
            for b, k in info[a][0].items():
                if b in info:
                    if b in unsure and b not in tocs and a in tocs: tocs[b] = tocs[a] + k
                    q.append(b)
        for a in live:
            for b, k in info[a][0].items():
                if b in info and a in tocs and tocs.get(b) != tocs[a] + k: clash[b] = a
        print('table pointer differs across %d direct calls: %s' % (len(clash), ['%X<-%X' % x for x in list(clash.items())[:12]]))
        print('%d functions between two tables, %d without one' % (len(unsure & live), len(live - tocs.keys())))
        natives = [a for a in natives if a in live]
        jobs = []
        for a in natives:
            jobs.append((a, {p: raw[p] for p in info[a][1]} | {b: ('old',) if raw[b][0] == 'old' else ('n',) for b in info[a][0] if b in raw and b not in info[a][1]}, {b for b in info[a][0] if b in real} | {a}, tocs.get(a)))
        fn = {}
        for r in ex.map(prep_many, [jobs[i:i + 100] for i in range(0, len(jobs), 100)]):
            for f in r: fn[f.a] = f
        taken, segs = opds(elf, J)
        taken |= wrap
        print('%d functions, %d blocks, %d statements, %d entered through pointers' % (len(fn), sum(len(f.bl) for f in fn.values()), sum(1 for f in fn.values() for b in f.bl for o in b.ops if o.k != 's' or o.t), len(taken & fn.keys())))
        solve(fn, None, taken, log)
        print('own table pointer, called from another table:', ['%X<-%X' % (b, a) for b, a in clash.items() if any(o.u >> 2 & 1 and o.k == 's' for bb in fn[b].bl for o in bb.ops)][:12])
        print('\n'.join(log[:12]))
        odd = collections.Counter()
        for f in fn.values():
            f.wrapped = {f.a} & taken
            for r in each(f.P & (NONVOL | bits(G, 0, 11, 12) | bits(F, 0) | bits(V, 0, 1, *range(14, 20)) | (255 << C) | 7 << CTR)): odd['takes ' + name(r)] += 1
            for r in each(f.D & ~ABI_RET): odd['gives ' + name(r)] += 1
        for w in ('takes r22', 'takes c6', 'takes r0', 'takes lr', 'takes ctr', 'takes v0', 'gives r5', 'gives c6'):
            r = NUM[w[6:]]; print(w, ['%X' % f.a for f in fn.values() if (f.P if w[0] == 't' else f.D) >> r & 1][:8])
        print(dict(odd.most_common(60))); print('stack pointer lost: %d; no table pointer: %d' % (sum(f.lost for f in fn.values()), sum(f.toc is None for f in fn.values())))
        if why: print(sum(why.values()), 'old:', why.most_common(40))
        if dst: write(dst, src, fn, hle, keep, taken, raw)
    TABLES.update(glue=glue, never=never, tocs=tocs)
    return raw, fn, hle, keep, wrap, taken, at, called, segs

def write(dst, src, fn, hle, keep, taken, raw):
    os.makedirs(dst, exist_ok=True); want = set()
    def put(name, data):                         # unchanged files keep their date, so the build skips them
        want.add(name); p = os.path.join(dst, name)
        if os.path.exists(p):
            with open(p, 'rb') as f:
                if f.read() == data: return
        with open(p, 'wb') as f: f.write(data)
    for name in ('ppu_recomp.h', 'ppu_hle_nids.cpp'):
        with open(os.path.join(src, name), 'rb') as f: put(name, f.read())
    first = []                                   # the helpers every lifted file starts with
    for l in open(os.path.join(src, 'ppu_recomp_000.cpp'), encoding='latin-1'):
        if l.startswith('void func_') and l.rstrip().endswith('{'): break
        first.append(l)
    hd = ''.join(first); ext = set()
    old = dict(keep)
    for a in hle:
        if a in taken or a in keep: old[a] = [hle[a]]
    names = {a for a, f in fn.items() if f.wrapped} | old.keys()
    H = ['#pragma once', hd, HEADER] + sorted(EXT)
    H += ['void func_%08X(ppu_context* ctx);' % a for a in sorted(names)] + [proto(fn[a]) + ';' for a in sorted(fn)]
    put('ppu_nat.h', ('\n'.join(H) + '\n').encode('latin-1'))
    out = []; n = [0]; total = 0
    def flush():
        put('ppu_recomp_%03d.cpp' % n[0], ('#include "ppu_nat.h"\n\n' + '\n'.join(out) + '\n').encode('latin-1'))
        n[0] += 1; out.clear()
    for a in sorted(fn):
        L = emit(fn[a], fn, hle); total += len(L); out.extend(L)
        if len(out) > LINES: flush()
    for a in sorted(old): out += ['void func_%08X(ppu_context* ctx) {' % a, '    PPU_MM_SNAP'] + ['        ' + t for t in old[a]] + ['}']
    flush()
    out += ['extern "C" {', 'extern const func_entry function_table[];', 'const func_entry function_table[] = {'] + ['    { 0x%XULL, func_%08X, "func_%08X" },' % (a, a, a) for a in sorted(names)] + ['    { 0, 0, 0 }', '};', 'extern const uint64_t function_table_count;', 'const uint64_t function_table_count = %d;' % len(names), '}']
    flush()
    for p in os.listdir(dst):
        if p not in want and p.startswith('ppu_'): os.remove(os.path.join(dst, p))
    print('%d lines in %d files; %d entries' % (total, n[0], len(names)))

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], {0x770470, 0x7DE628, 0x2F87C8, 0x8CF818, 0x8D11F8, 0x2F9DF0, 0x774EC8, 0x1FF488})
