"""Fallbacks for systems without curl, xz or bsdtar/7z. Only the Python standard library is used.
  pytools.py get <url> [file]                       download (to stdout without a file)
  pytools.py untar <archive> <dir> [strip]          unpack .tar.gz/.tar.xz, dropping <strip> leading folders
  pytools.py assets <owner/repo>                    the newest release's download addresses, one per line
  pytools.py iso <image.iso> <dir> <top-folder>     copy one top-level folder out of an ISO 9660 image
"""
import json, os, re, shutil, struct, sys, tarfile, urllib.request

def get(url, out=None):
    req = urllib.request.Request(url, headers={"User-Agent": "recomp-installer"})
    for attempt in range(3):
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                dst = open(out, "wb") if out else sys.stdout.buffer
                shutil.copyfileobj(r, dst, 1 << 20)
                if out: dst.close()
                return
        except OSError:
            if attempt == 2: raise

def assets(repo):
    """GitHub's API answers 60 questions an hour per internet connection, which RecompLauncher, a
    shared connection or a VPN can use up: then its download page says the same."""
    def ask(url):
        return urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "recomp-installer"}), timeout=60)
    try:
        with ask("https://api.github.com/repos/%s/releases/latest" % repo) as r:
            urls = [a["browser_download_url"] for a in json.load(r)["assets"]]
    except (OSError, ValueError, KeyError):
        with ask("https://github.com/%s/releases/latest" % repo) as r:
            tag = r.geturl().rsplit("/", 1)[-1]
        with ask("https://github.com/%s/releases/expanded_assets/%s" % (repo, tag)) as r:
            urls = ["https://github.com" + u for u in re.findall(r'href="(/%s/releases/download/[^"]+)"' % re.escape(repo), r.read().decode("utf-8", "replace"))]
    print("\n".join(urls))

def untar(arc, dest, strip=0):
    strip = int(strip)
    with tarfile.open(arc) as t:
        for m in t.getmembers():
            parts = m.name.split("/")[strip:]
            if not parts or ".." in parts or m.name.startswith("/"): continue
            m.name = "/".join(parts)
            if m.islnk(): m.linkname = "/".join(m.linkname.split("/")[strip:])
            t.extract(m, dest)

def iso(image, dest, top):
    f = open(image, "rb")
    def sector(n, count=1):
        f.seek(n * 2048); return f.read(2048 * count)
    pvd = sector(16)
    if pvd[1:6] != b"CD001": sys.exit("not an ISO 9660 image")
    def records(extent, size):
        data = sector(extent, (size + 2047) // 2048)
        i = 0
        while i < size:
            n = data[i]
            if n == 0:  # records never cross a sector boundary
                i = (i // 2048 + 1) * 2048; continue
            r = data[i:i + n]
            loc, ln = struct.unpack_from("<I", r, 2)[0], struct.unpack_from("<I", r, 10)[0]
            name = r[33:33 + r[32]]
            i += n
            if name in (b"\0", b"\1"): continue
            yield name.decode("latin-1").split(";")[0], loc, ln, r[25]
    def walk(extent, size, out):
        os.makedirs(out, exist_ok=True)
        pending = {}  # multi-extent files (over 4 GB) arrive as several records with flag 0x80
        for name, loc, ln, flags in records(extent, size):
            path = os.path.join(out, name)
            if flags & 2:
                walk(loc, ln, path); continue
            pending.setdefault(path, []).append((loc, ln))
            if flags & 0x80: continue
            with open(path, "wb") as o:
                for l, n in pending.pop(path):
                    f.seek(l * 2048)
                    while n:
                        b = f.read(min(n, 1 << 20)); o.write(b); n -= len(b)
    root = pvd[156:190]
    for name, loc, ln, flags in records(struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0]):
        if flags & 2 and name.upper() == top.upper():
            walk(loc, ln, os.path.join(dest, top)); return
    sys.exit(f"{top} not found in the image")

if __name__ == "__main__":
    {"get": get, "assets": assets, "untar": untar, "iso": iso}[sys.argv[1]](*sys.argv[2:])
