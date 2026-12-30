"""Turns the translated SPU programs into plain C++-style functions with local registers.

The lifter writes one C function per basic block, every register living in ctx->gpr[]. Here the blocks that jump
to each other are joined into one function whose registers are locals; ctx is filled in only where other code can see
it (calls, channels, hooks, leaving). func_X(ctx) stays for every address, as a door into the joined function: calls by
address, the hooks of the native code (SPU_NLEAF, ...) and the runtime's dispatch find what they found before.

A jump stays inside only when the lifted SPU_DIRECT would have gone straight to its target (spu_region_stay).

usage: spu_native.py <spu dir> <out dir>     (every */spu_recomp.c, other files are copied; only changed files are written)
"""
import os, re, shutil, sys

LIMIT = 300                                      # blocks in one function at most
FUNC = re.compile(r'^(SPU_FN )?void (\w+_func_[0-9A-F]{8})\(spu_context\* ctx\) \{\n(.*?)^\}\n', re.M | re.S)
GPR = re.compile(r'ctx->gpr\[(\d+)\]')
SET = re.compile(r'^ctx->gpr\[(\d+)\] = (.*;)$')
JUMP = re.compile(r'^(?:if \((.*)\) )?\{ SPU_DIRECT\(ctx, (0x[0-9A-Fa-f]+), (\w+)\); \}$')
LOOP = re.compile(r'^if \((.*)\) goto (loc_[0-9A-F]{8});$')
LINKJ = re.compile(r'^(ctx->gpr\[\d+\] = spu_link\(0x[0-9A-Fa-f]+\);) (\{ SPU_DIRECT\(.*\); \})$')
LEAVE = re.compile(r'^if \((.*?)\) (\{ (?:SPU_RET\(ctx\);|ctx->.*return;) \})$')
LEFT = re.compile(r'^(SPU_RET\(ctx\);|SPU_RET_REG\(ctx, \d+\);|(?:ctx->\w+ = [^;]*; )*(?:g_spu_trampoline_fn = \w+; |spu_stop\(ctx\); )return;)$')

GOTO = re.compile(r'\bgoto (\w+);')


def statements(body):
    """lines, those that belong together joined: #if .. #endif, open brackets"""
    out, keep, deep = [], [], 0
    for l in body.split('\n'):
        if not l.strip():
            continue
        s = re.sub(r'"(\\.|[^"\\])*"|/\*.*?\*/', '', l)
        if s.lstrip().startswith('#if'): deep += 1
        keep.append(l)
        if s.lstrip().startswith('#endif'): deep -= 1
        t = '\n'.join(re.sub(r'"(\\.|[^"\\])*"|/\*.*?\*/', '', k) for k in keep)
        if deep == 0 and t.count('(') == t.count(')') and t.count('{') == t.count('}'):
            out.append('\n'.join(keep) if len(keep) > 1 else l.strip()); keep = []
    if keep: raise ValueError('open statement: ' + keep[0])
    return out


def bare(t):
    """does it use nothing of ctx but registers and local store?"""
    return 'ctx' not in re.sub(r'spu_ls_(read|write)128\(ctx,', '', GPR.sub('', t))


def regs(t): return {int(x) for x in GPR.findall(t)}
def local(t): return GPR.sub(r'g\1', t)


class Block:
    def __init__(self, name, fn, body):
        self.name, self.fn, self.head, self.ops, self.done, self.shut = name, fn, [], [], None, False
        if re.search(r'^ +(const )?u128 \w', body, re.M):      # written with locals already
            self.done = f'{fn}void {name}(spu_context* ctx) {{\n{body}}}\n'; return
        for s in statements(body):
            m = LINKJ.match(s)
            for p in (m.groups() if m else (s,)): self.op(p)
        if any('bend_state ' in h for h in self.head):          # a hook whose variable is used further on
            self.ops = [('open', h) for h in self.head] + self.ops; self.head = []; self.shut = True

    def op(self, s):
        o = self.ops
        if s.startswith('/*') and s.endswith(('*/;', '*/')) and s.count('*/') == 1: return
        m = re.match(r'^(\w+):;?$', s)
        if m: o.append(('label', m[1])); return
        m = JUMP.match(s)
        if m and (m[1] is None or bare(m[1])): o.append(('jump', m[1], m[2], m[3])); return
        m = LOOP.match(s)
        if m and bare(m[1]): o.append(('loop', m[1], m[2])); return
        m = LEAVE.match(s)
        if m and '{' not in m[1] and m[1].count('(') == m[1].count(')'): o.append(('leave', m[1], m[2])); return
        if LEFT.match(s): o.append(('leave', None, s)); return
        m = SET.match(s)
        if m and bare(m[2]) and m[2].count(';') == 1: o.append(('set', int(m[1]), m[2])); return
        if bare(s) and re.match(r'^(/\*.*?\*/ )?spu_\w+\([^;{}]*\);$', s): o.append(('do', s)); return
        m = re.match(r'^#ifdef \w+\n(\w+):;\n#endif$', s)
        if m: o.append(('label', m[1])); return
        # everything else sees ctx itself. What the ports' hooks do first stays in the door.
        if not o and re.match(r'^(SPU_[A-Z]|#if)', s): self.head.append(s)
        else: o.append(('open', s))

    def free(self):
        return not (self.head or self.done or self.shut)

    def leaves(self):
        return bool(self.ops) and self.ops[-1][0] in ('jump', 'leave') and self.ops[-1][1] is None


def uses(op):
    k = op[0]
    if k == 'set': return regs(op[2]), {op[1]}
    if k == 'do': return regs(op[1]), set()
    if k in ('jump', 'loop', 'leave') and op[1]: return regs(op[1]), set()
    return set(), set()


def join(blocks):
    """groups of blocks that jump to each other; a block with something in its door is only entered by it"""
    up = {n: n for n in blocks}; size = dict.fromkeys(blocks, 1)
    def top(n):
        while up[n] != n: up[n] = up[up[n]]; n = up[n]
        return n
    for b in blocks.values():
        for op in b.ops:
            if op[0] == 'jump' and op[3] in blocks and blocks[op[3]].free():
                x, y = top(b.name), top(op[3])
                if x != y and size[x] + size[y] <= LIMIT: up[y] = x; size[x] += size[y]
    groups = {}
    for n in blocks: groups.setdefault(top(n), []).append(blocks[n])
    return list(groups.values())


def write(group, number, prefix):
    if group[0].done: return '', {group[0].name: group[0].done}
    here = {b.name: i for i, b in enumerate(group)}
    inside = lambda op: op[0] == 'jump' and op[3] in here and group[here[op[3]]].free()
    # points: every op of every block. Where a run goes on, forward (what may have been changed) and back (what is needed)
    at = {}; P = []
    for i, b in enumerate(group):
        at[i] = len(P); P += [(i, k, op) for k, op in enumerate(b.ops)] + [(i, len(b.ops), ('end',))]
    aim = {}                                      # target -> the point where a jump to it that may not stay inside goes
    for i, k, op in list(P):
        if inside(op) and op[3] not in aim: aim[op[3]] = len(P); P.append((len(group), 0, ('out', None, op[2], op[3])))
    lab = {(i, op[1]): p for p, (i, k, op) in enumerate(P) if op[0] == 'label'}
    nxt = []
    for p, (i, k, op) in enumerate(P):
        s = []
        if op[0] not in ('end', 'out') and not (op[0] in ('jump', 'leave') and op[1] is None): s.append(p + 1)
        if inside(op): s += [at[here[op[3]]], aim[op[3]]]
        if op[0] == 'loop': s.append(lab[(i, op[2])])
        if op[0] == 'open': s += [lab[(i, l)] for l in GOTO.findall(op[1])]
        nxt.append(s)
    prev = [[] for _ in P]
    for p, s in enumerate(nxt):
        for q in s: prev[q].append(p)
    U = [uses(op) for _, _, op in P]
    dirty = [set() for _ in P]                    # before each point
    work = list(range(len(P)))
    while work:
        p = work.pop(); op = P[p][2]
        out = set() if op[0] == 'open' else dirty[p] | U[p][1]
        for q in nxt[p]:
            if not out <= dirty[q]: dirty[q] |= out; work.append(q)
    spills = lambda op: op[0] in ('open', 'leave', 'end', 'out') or op[0] == 'jump' and not inside(op)
    need = [set() for _ in P]
    work = list(range(len(P)))
    while work:
        p = work.pop(); op = P[p][2]
        after = set().union(*[need[q] for q in nxt[p]]) if nxt[p] else set()
        n = (set() if op[0] == 'open' else after - U[p][1]) | U[p][0]
        if spills(op): n |= dirty[p]
        if n != need[p]:
            need[p] = n; work += prev[p]
    put = lambda s: ''.join(f'ctx->gpr[{r}] = g{r}; ' for r in sorted(s))
    get = lambda s: ''.join(f'g{r} = ctx->gpr[{r}]; ' for r in sorted(s))
    L = []; every = set().union(*[u | w for u, w in U], *need) if P else set()
    alone = len(group) == 1 and not any(inside(op) for _, _, op in P)
    if not alone:
        L.append(f'static SPU_FN void {prefix}n{number}(spu_context* ctx) {{')
    decl = []
    if every: decl.append('    u128 ' + ', '.join(f'g{r}' for r in sorted(every)) + ';')
    body = []
    for i, b in enumerate(group):
        first = at[i]
        if not alone: body.append(f'  b{i}:;')
        for k, op in enumerate(b.ops):
            p = first + k; d = dirty[p]
            if op[0] == 'label': body.append(f'  {op[1]}_{i}:;')
            elif op[0] == 'set': body.append(f'    g{op[1]} = {local(op[2])}')
            elif op[0] == 'do': body.append('    ' + local(op[1]))
            elif op[0] == 'loop': body.append(f'    if ({local(op[1])}) goto {op[2]}_{i};')
            elif op[0] == 'leave':
                body.append((f'    if ({local(op[1])}) {{ ' if op[1] else '    { ') + put(d) + op[2] + ' }')
            elif op[0] == 'open':
                body.append('    ' + put(d)); body.append(GOTO.sub(lambda m: '{ ' + get(need[lab[(i, m[1])]]) + f'goto {m[1]}_{i}; }}', op[1])); body.append('    ' + get(need[p + 1]))
            elif op[0] == 'jump':
                c = f'    if ({local(op[1])}) {{ ' if op[1] else '    { '
                if inside(op): c += f'if (spu_region_stay(ctx, {op[2]})) {{ ctx->pc = {op[2]}; goto b{here[op[3]]}; }} goto x{here[op[3]]}; }}'; body.append(c); continue
                body.append(c + put(d) + f'SPU_DIRECT(ctx, {op[2]}, {op[3]}); }}')
        if not b.leaves(): body.append('    ' + put(dirty[first + len(b.ops)]) + 'return;')
    for t, p in aim.items(): body.append(f'  x{here[t]}: ' + put(dirty[p]) + f'SPU_DIRECT(ctx, {P[p][2][2]}, {t});')
    body = [l for l in body if l.strip()]
    doors = {}
    if alone:
        b = group[0]
        doors[b.name] = '\n'.join([f'{b.fn}void {b.name}(spu_context* ctx) {{'] + b.head + decl + (['    ' + get(need[0])] if need[0] else []) + body + ['}', ''])
        return '', doors
    sw = [f'    switch ({prefix}at) {{'] + [f'        case {i}: {get(need[at[i]])}goto b{i};' for i in range(len(group))] + ['        default: __builtin_unreachable();', '    }']
    L += decl + sw + body + ['}', '']
    for i, b in enumerate(group):
        doors[b.name] = '\n'.join([f'{b.fn}void {b.name}(spu_context* ctx) {{'] + b.head + [f'    {prefix}at = {i}; SPU_TAILCALL({prefix}n{number}(ctx));', '}', ''])
    return '\n'.join(L), doors


def convert(src):
    src = src.replace('\r\n', '\n')
    found = list(FUNC.finditer(src))
    if not found: return src, (0, 0, 0)
    blocks = {}
    for m in found:
        if m[2] in blocks: raise ValueError('twice: ' + m[2])
        blocks[m[2]] = Block(m[2], m[1] or '', m[3])
    left = re.sub(r'/\*.*?\*/', '', FUNC.sub('', src), flags=re.S)
    prefix = re.match(r'(\w*?)func_', found[0][2])[1]
    bodies, doors = [], {}
    groups = join(blocks)
    for n, g in enumerate(groups):
        t, d = write(g, n, prefix)
        doors.update(d)
        if t: bodies.append((n, t))
    out, pos = [], 0
    for k, m in enumerate(found):
        out.append(src[pos:m.start()])
        if k == 0:
            out.append(f'static SPU_THREAD_LOCAL uint32_t {prefix}at;        /* which block the door leads to */\n')
            out.append(''.join(f'static SPU_FN void {prefix}n{n}(spu_context* ctx);\n' for n, _ in bodies) + '\n')
        out.append(doors[m[2]]); pos = m.end()
    tail = src[pos:]
    text = ''.join(out)
    # the joined functions go last, before the table of addresses
    text += '\n' + '\n'.join(t for _, t in bodies) + tail
    return text.replace('do not edit by hand. */', 'do not edit by hand. Rewritten by spu_native.py. */', 1), (len(blocks), len(groups), len(bodies))


def put_file(path, data):
    if os.path.exists(path) and open(path, 'rb').read() == data: return 0
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f: f.write(data)
    return 1


def main(spu, out):
    total = [0, 0, 0]; changed = 0; kept = set()
    for d, sub, files in os.walk(spu):
        rel = os.path.relpath(d, spu)
        for f in files:
            if not f.endswith(('.c', '.h', '.inc')): continue
            data = open(os.path.join(d, f), 'rb').read()
            if f == 'spu_recomp.c':
                try: text, n = convert(data.decode('utf-8'))
                except ValueError as e: sys.exit(f'{rel}: {e}')
                total = [a + b for a, b in zip(total, n)]; data = text.encode('utf-8')
            to = os.path.normpath(os.path.join(out, rel, f)); kept.add(to)
            changed += put_file(to, data)
    for d, sub, files in os.walk(out):
        for f in files:
            p = os.path.normpath(os.path.join(d, f))
            if p not in kept and f == 'spu_recomp.c': os.remove(p)
    left = 0
    for p in kept:
        if p.endswith('spu_recomp.c'): left += len(re.findall(r'^    +ctx->gpr\[\d+\] = spu_(?!rdch|link|pref_u32\(spu_rchcnt)', open(p, encoding='utf-8').read(), re.M))
    print(f'spu_native: {total[0]} blocks in {total[1]} functions; {left} translated register statements left; {changed} files written')


if __name__ == '__main__':
    if len(sys.argv) != 3: sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
