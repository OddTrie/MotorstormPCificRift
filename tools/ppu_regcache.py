#!/usr/bin/env python3
"""Keep PPU registers in host locals inside each lifted function.

  tools/ppu_regcache.py <in.cpp> <out.cpp> [--stats]

The lifter writes every register access as ctx->gpr[N] / ctx->cr / ctx->xer /
ctx->ctr. Guest loads and stores are relaxed atomics with out-of-line slow
paths, so the compiler must assume any of them can change *ctx: every
register read is a reload and every write a store. This pass gives each
function locals for the registers it uses (gpr, cr, xer, ctr) and writes them
back only where other code can look at ctx:

  - before a line that passes ctx on (a call, DRAIN_TRAMPOLINE, an HLE or
    syscall helper) the registers that may have changed since the last sync
    are stored; the line itself runs on ctx exactly as before;
  - at each return the registers that may have changed are stored.

Per register two facts flow forward over the lines:
  valid: the local holds the register's current value;
  dirty: the local is newer than ctx (may-analysis; dirty implies valid).
A line that reads a register that is not valid reloads it first (ctx is
current then: a register is only invalid after entry or a sync, both of which
leave ctx current). Where paths meet at a label, a register valid on any
incoming path is made valid on all of them: the other edges reload it.

The values every other function sees in ctx are the lifter's. A function the
pass does not understand (a goto or return inside a line that passes ctx, a
multi-line block, a register indexed by a variable) is left unchanged.
"""
import re
import sys

HDR = re.compile(r'^(?:static\s+)?void\s+(func_[0-9A-Fa-f_]+)\(ppu_context\*\s*ctx\)\s*\{\s*$')
REG = re.compile(r'ctx->(gpr\[(\d+)\]|cr\b|xer\b|ctr\b)')
SYNC = re.compile(r'\bctx\b(?!\s*->)')
LABEL = re.compile(r'^\s*(loc_[0-9A-Fa-f_]+)\s*:\s*$')
GOTO = re.compile(r'\bgoto\s+(\w+)\s*;')
TERM = re.compile(r'^\s*(?:goto\s+\w+|return)\s*;\s*$')
WRITE_AFTER = re.compile(r'\s*(?:=(?!=)|\+=|-=|\*=|/=|%=|&=|\|=|\^=|<<=|>>=|\+\+|--)')
SINGLE_ASSIGN = re.compile(r'^\s*ctx->(gpr\[(\d+)\]|cr\b|xer\b|ctr\b)\s*=(?!=)([^;]*);\s*$')
STRLIT = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'')

TYPES = {'cr': 'uint32_t', 'xer': 'uint32_t', 'ctr': 'uint64_t'}


def key_of(m):
    return 'g' + m.group(2) if m.group(2) is not None else m.group(1)


def local(k):
    return '_rc_' + k


def ctx_expr(k):
    return 'ctx->gpr[%s]' % k[1:] if k.startswith('g') else 'ctx->' + k


def ctype(k):
    return 'uint64_t' if k.startswith('g') else TYPES[k]


def order(ks):
    return sorted(ks, key=lambda k: (not k.startswith('g'), int(k[1:]) if k.startswith('g') else 0, k))


def line_regs(s):
    """(used, written) register keys in one line."""
    used, written = set(), set()
    for m in REG.finditer(s):
        k = key_of(m)
        used.add(k)
        pre = s[:m.start()].rstrip()
        if pre.endswith('&') and not pre.endswith('&&'):
            written.add(k)          # address taken: a helper may write it
        elif WRITE_AFTER.match(s, m.end()):
            written.add(k)
        elif pre.endswith('++') or pre.endswith('--'):
            written.add(k)
    return used, written


def transform(name, body):
    """Write-through: every register write still stores to ctx at once
    (ctx->R = (_rc_R = value)); reads use the local while it is known to hold
    the register. A register is known after the line that reads or writes it
    and stays known until a line that passes ctx on, or one that hands a
    helper its address. Where paths meet at a label only what is known on
    every incoming path stays known."""
    text = '\n'.join(body)
    if re.search(r'ctx->gpr\s*\[\s*[^0-9\s]', text) or re.search(r'ctx->gpr(?!\s*\[)', text):
        return None, 'indexed gpr'
    n = len(body)
    labels = {}
    for i, s in enumerate(body):
        m = LABEL.match(s)
        if m:
            labels[m.group(1)] = i
    d = 0
    for s in body:
        if d != 0:
            return None, 'multi-line block'
        c = STRLIT.sub('', s)
        d += c.count('{') - c.count('}')
    if d != 0:
        return None, 'unbalanced braces'
    info = []
    allused = set()
    for i, s in enumerate(body):
        sync = bool(SYNC.search(re.sub(r'ctx\s*->', '', s)))
        gotos = GOTO.findall(s)
        for g in gotos:
            if g not in labels:
                return None, 'goto to unknown label'
        used, addr, incdec = set(), set(), False
        for m in REG.finditer(s):
            k = key_of(m)
            used.add(k)
            pre = s[:m.start()].rstrip()
            if pre.endswith('&') and not pre.endswith('&&'):
                addr.add(k)
            if pre.endswith('++') or pre.endswith('--') or re.match(r'\s*(\+\+|--)', s[m.end():]):
                incdec = True
        if incdec:
            return None, 'increment'
        if sync:
            used = set()
        pure = set()
        m = SINGLE_ASSIGN.match(s)
        if m and not sync:
            k = 'g' + m.group(2) if m.group(2) is not None else m.group(1)
            if k not in {key_of(x) for x in REG.finditer(m.group(3))}:
                pure.add(k)
        loc = used - addr                 # occurrences turned into locals
        allused |= loc
        info.append(dict(sync=sync, loc=loc, addr=addr, gotos=gotos, need=loc - pure,
                         term=bool(TERM.match(s))))
    if not allused:
        return None, 'no registers'

    def succs(i):
        r = []
        if not info[i]['term'] and i + 1 < n:
            r.append(i + 1)
        for g in info[i]['gotos']:
            r.append(labels[g])
        return r

    preds = [[] for _ in range(n)]
    reached = [False] * n
    stack = [0] if n else []
    while stack:
        i = stack.pop()
        if reached[i]:
            continue
        reached[i] = True
        for j in succs(i):
            stack.append(j)
    for i in range(n):
        if reached[i]:
            for j in succs(i):
                preds[j].append(i)
    ALL = frozenset(allused)
    vin = [set(ALL) if reached[i] else None for i in range(n)]   # greatest fixed point
    if n:
        vin[0] = set()

    def outs(i):
        x = info[i]
        if x['sync']:
            return set()
        return (vin[i] | x['loc']) - x['addr']

    changed = True
    while changed:
        changed = False
        for j in range(n):
            if not reached[j] or j == 0:
                continue
            ps = preds[j]
            v = set.intersection(*[outs(p) for p in ps]) if ps else set()
            if v != vin[j]:
                vin[j] = v
                changed = True
    if n and preds[0]:
        return None, 'loop to entry'

    def reload(ks):
        return ' '.join('%s = %s;' % (local(k), ctx_expr(k)) for k in order(ks))

    def rewrite(s, x):
        # writes: ctx->R op EXPR;  ->  ctx->R = (_rc_R op (EXPR));   reads -> _rc_R
        out, pos = [], 0
        for m in REG.finditer(s):
            k = key_of(m)
            if k not in x['loc'] or m.start() < pos:
                continue
            w = WRITE_AFTER.match(s, m.end())
            if w:
                op = w.group(0).strip()
                e0 = w.end(); dpt = 0; e = e0
                while e < len(s):
                    ch = s[e]
                    if ch in '([{': dpt += 1
                    elif ch in ')]}':
                        if dpt == 0: break
                        dpt -= 1
                    elif ch == ';' and dpt == 0: break
                    e += 1
                expr = REG.sub(lambda mm: local(key_of(mm)) if key_of(mm) in x['loc'] else mm.group(0), s[e0:e])
                out.append(s[pos:m.start()])
                out.append('%s = (%s %s (%s))' % (ctx_expr(k), local(k), op, expr.strip()))
                pos = e
            else:
                out.append(s[pos:m.start()]); out.append(local(k)); pos = m.end()
        out.append(s[pos:])
        return ''.join(out)

    out = []
    decl = ' '.join('%s %s;' % (ctype(k), local(k)) for k in order(allused))
    inserted = False
    for i, s in enumerate(body):
        if not inserted and 'PPU_MM_SNAP' in s:
            out.append(s); out.append('        ' + decl); inserted = True
            continue
        x = info[i]
        if vin[i] is None or x['sync']:
            out.append(s)
            continue
        rl = reload(x['need'] - vin[i])
        if rl:
            out.append('        ' + rl)
        t = rewrite(s, x)
        vo = outs(i)
        def gfix(m, vo=vo):
            fx = reload(vin[labels[m.group(1)]] - vo)
            return ('{ %s goto %s; }' % (fx, m.group(1))) if fx else m.group(0)
        t = GOTO.sub(gfix, t)
        out.append(t)
        if not x['term'] and i + 1 < n and vin[i + 1] is not None:
            fx = reload(vin[i + 1] - vo)
            if fx:
                out.append('        ' + fx)
    if not inserted:
        out.insert(0, '        ' + decl)
    return out, None


def main():
    src, dst = sys.argv[1], sys.argv[2]
    lines = open(src, encoding='utf-8', errors='surrogateescape').read().split('\n')
    out = []
    i = 0
    done = skipped = 0
    reasons = {}
    while i < len(lines):
        m = HDR.match(lines[i])
        if not m:
            out.append(lines[i])
            i += 1
            continue
        j = i + 1
        while j < len(lines) and lines[j] != '}':
            j += 1
        body = lines[i + 1:j]
        res, why = transform(m.group(1), body)
        out.append(lines[i])
        if res is None:
            out.extend(body)
            skipped += 1
            reasons[why] = reasons.get(why, 0) + 1
        else:
            out.extend(res)
            done += 1
        if j < len(lines):
            out.append(lines[j])
        i = j + 1
    open(dst, 'w', encoding='utf-8', errors='surrogateescape', newline='\n').write('\n'.join(out))
    if '--stats' in sys.argv:
        print('%s: %d functions cached, %d left as is %s' % (src, done, skipped, reasons))


if __name__ == '__main__':
    main()
