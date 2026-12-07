"""Validate build/.ninja_deps before a build and cut off a corrupt tail.

Ninja 1.13 recovers from a bad path record (e.g. a duplicate id left by two
ninja processes writing the log at once) by truncating *after* the bad record,
so the warning "premature end of file; recovering" repeats on every build and
every deps record appended after it is never read back.  Each build then sees
"stored deps info out of date" for every TU it compiled last time and rebuilds
all ~425 steps.  This script mirrors ninja's loader and truncates the file at
the first record ninja would reject (a copy is kept as .ninja_deps.bad).
Usage: python ninja_deps_check.py <build dir>
"""
import os, shutil, struct, sys

def main(build_dir):
    path = os.path.join(build_dir, ".ninja_deps")
    if not os.path.exists(path):
        return 0
    with open(path, "rb") as f:
        d = f.read()
    if d[:12] != b"# ninjadeps\n" or len(d) < 16:
        return 0
    p, good, n, seen = 16, 16, 0, set()
    while p + 4 <= len(d):
        sz = struct.unpack_from("<I", d, p)[0]
        is_deps, sz = sz >> 31, sz & 0x7FFFFFFF
        if sz % 4 or p + 4 + sz > len(d):
            break
        body = d[p + 4:p + 4 + sz]
        if is_deps:
            if sz < 12:
                break
            ids = struct.unpack_from("<%dI" % (sz // 4), body)
            if ids[0] >= n or any(i >= n for i in ids[3:]):
                break
        else:
            name = body[:-4].rstrip(b"\0")
            if (~struct.unpack_from("<I", body, sz - 4)[0]) & 0xFFFFFFFF != n or name in seen:
                break
            seen.add(name)
            n += 1
        p += 4 + sz
        good = p
    if good < len(d):
        shutil.copyfile(path, path + ".bad")
        with open(path, "r+b") as f:
            f.truncate(good)
        print("ninja_deps_check: corrupt record at offset %d; truncated %d -> %d bytes "
              "(copy in .ninja_deps.bad). TUs whose deps were lost rebuild once."
              % (good, len(d), good))
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "."))
