"""Packs a staged folder into a .tar.xz for Linux (RecompLauncher's portable Linux download).

Windows' tar keeps no executable bits, so this sets them: 0755 for shell scripts, 0644 for the rest.
Entries are relative to the folder (no folder on top), owned by uid/gid 0.

    python pack_tarball.py <folder> <out.tar.xz>
"""
import os
import sys
import tarfile


def main():
    src, out = sys.argv[1], sys.argv[2]

    def norm(ti):
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ""
        if ti.isdir():
            ti.mode = 0o755
        elif ti.isfile():
            ti.mode = 0o755 if ti.name.endswith(".sh") else 0o644
        return ti

    with tarfile.open(out + ".tmp", "w:xz", preset=6) as t:
        for name in sorted(os.listdir(src)):
            t.add(os.path.join(src, name), arcname=name, filter=norm)
    os.replace(out + ".tmp", out)


if __name__ == "__main__":
    main()
