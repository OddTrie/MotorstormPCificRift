"""Aggregate a Deck `perf script` dump by thread and function, using the exe's MSVC/lld map.

usage: python -I tools/deck_symagg.py <perf_script.txt> <MotorStormPR.map> [--comm "spu job"] [--top 40] [--by obj]

perf script must be produced with: perf script -F comm,tid,ip,dso
The exe is loaded at its preferred base under Wine, so IPs match the map's Rva+Base column.
--by obj groups by the object file (lifted chunk / SPU module) instead of the function.
"""
import bisect, collections, re, sys


def load_map(path):
    addrs, names, objs = [], [], []
    pat = re.compile(r'^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+(?:f\s+)?(?:i\s+)?(\S+)?')
    with open(path, errors='replace') as f:
        for line in f:
            m = pat.match(line)
            if not m:
                continue
            a = int(m.group(2), 16)
            if a < 0x140000000:
                continue
            addrs.append(a); names.append(m.group(1)); objs.append(m.group(3) or '?')
    order = sorted(range(len(addrs)), key=addrs.__getitem__)
    return [addrs[i] for i in order], [names[i] for i in order], [objs[i] for i in order]


def main():
    args = sys.argv[1:]
    comm_filter = None; top = 40; by = 'sym'
    if '--comm' in args:
        i = args.index('--comm'); comm_filter = args[i + 1]; del args[i:i + 2]
    if '--top' in args:
        i = args.index('--top'); top = int(args[i + 1]); del args[i:i + 2]
    if '--by' in args:
        i = args.index('--by'); by = args[i + 1]; del args[i:i + 2]
    addrs, names, objs = load_map(args[1])
    lo, hi = addrs[0], addrs[-1] + 0x100000
    per = collections.Counter(); comms = collections.Counter(); total = 0
    line_re = re.compile(r'^\s*(.+?)\s+(\d+)\s+([0-9a-fA-F]+)\s+\((.*)\)\s*$')
    with open(args[0], errors='replace') as f:
        for line in f:
            m = line_re.match(line)
            if not m:
                continue
            comm, ip, dso = m.group(1).strip(), int(m.group(3), 16), m.group(4)
            if comm_filter and not comm.startswith(comm_filter):
                continue
            total += 1; comms[comm] += 1
            if lo <= ip < hi:
                k = bisect.bisect_right(addrs, ip) - 1
                key = objs[k] if by == 'obj' else names[k]
            else:
                key = '[' + dso.split('/')[-1] + ']'
            per[(comm if not comm_filter else '', key)] += 1
    print('samples', total, dict(comms.most_common(8)))
    for (c, k), n in per.most_common(top):
        print('%6.2f%%  %-16s %s' % (100.0 * n / max(total, 1), c, k))


if __name__ == '__main__':
    main()
