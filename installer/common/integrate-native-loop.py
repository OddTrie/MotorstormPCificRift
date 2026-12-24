"""Replace the lifted 40D8 block in spu/jobmod_48b4ef089938_e0D70/spu_recomp.c with
the native loop from gen-native-loop.py (non-defer) and add the 8-vertex batch
from gen-bend-batch.py to 4560. Source of truth is the backup copy.

usage: integrate-native-loop.py <pristine spu_recomp.c> <target spu_recomp.c> <gen out.inc>
"""
import re, sys, subprocess
from pathlib import Path

src, dst, inc = map(Path, sys.argv[1:4])
P = 'jobmod_48b4ef089938_e0D70_'
gen = Path(__file__).with_name('gen-native-loop.py')
subprocess.run([sys.executable, str(gen), str(src), P, str(inc)], check=True)
s = src.read_text()
name = P + 'spu_func_000040D8'
m = re.search(r'void %s\(spu_context\* ctx\) \{\n.*?\n\}\n' % name, s, re.S)
assert m and s.count('void %s(spu_context* ctx) {' % name) == 1
nat = ('/* Native self-loop for 40D8/40D4 (gen-native-loop.py). Each back edge checks the\n'
       ' * same conditions SPU_DIRECT checks; any failure writes registers back and takes\n'
       ' * the normal SPU_DIRECT path, so behaviour matches the lifted chain. */\n'
       '#ifdef SPU_DIRECT_TAILCALLS\n'
       '#define SPU_NL_OK(c, p) (__builtin_expect(g_spu_direct > 0, 1) && ((p) & SPU_LS_MASK) && (c)->steps && \\\n'
       '        !g_spu_stack_reset_hint[((p) >> 2) & 1023u] && !((c)->int_enable && ((c)->event_status & (c)->event_mask)))\n'
       '#else\n'
       '#define SPU_NL_OK(c, p) 0\n'
       '#endif\n'
       '#define SPU_NL_LINKAGE\n'
       '#define SPU_NL_NAME %s\n' % name
       + inc.read_text() +
       '\n#undef SPU_NL_OK\n#undef SPU_NL_LINKAGE\n#undef SPU_NL_NAME\n')
s2 = s[:m.start()] + nat + s[m.end():]

# 8 vertices at a time (gen-bend-batch.py), called from the per-vertex loop 4560.
gen = Path(__file__).with_name('gen-bend-batch.py')
subprocess.run([sys.executable, str(gen), str(src), P, str(inc)], check=True)
head = 'void %sspu_func_00004560(spu_context* ctx) {\nloc_00004560:\n' % P
assert s2.count(head) == 1
s2 = s2.replace(head, inc.read_text() + '\n' + head.replace('loc_00004560:\n',
    '#if SPU_BEND_OK\n        bend_state bend = {0};\n#endif\n'
    'loc_00004560:\n#if SPU_BEND_OK\n        if (SPU_BEND_STEP(ctx, bend)) { SPU_DIRECT(ctx, 0x4654, %sspu_func_00004654); }\n#endif\n' % P))
dst.write_text(s2)
print('integrated', len(nat), 'bytes')
