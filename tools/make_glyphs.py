"""Draws per-device button glyphs as texture replacements (textures\\*.rpl).

The game's PS3 face-button glyphs are 56x56 DXT5 textures: a white symbol
inside a dark soft glow. This redraws them for each input-device variant the
D3D12 backend picks from cellPad_host_glyph_kind():
    kbm (keyboard), xbox, switch, generic.   ps uses the game's own art.

    python tools/make_glyphs.py [sheet.png] [--src DIR]  -> assets/textures + build/textures

File name: HHHHHHHH_FF_WxH_<variant>.rpl  = "RPL1", u32 w, u32 h, RGBA8 pixels.

With --src DIR (a folder holding the game's 65B4BAF9_A8_1280x720.png and
0715148F_A8_500x84.png, decoded from a TEX_DUMPCS=1 dump), it also builds
per-device overlays ("RPO1": same size as the game texture, alpha-blended over
it at upload) for the pre-race Default Controls screen and the "Press X to
Skip" bar. With 2F274C5B_A8_1280x720.png and 15C72F17_A8_1280x720.png there
too, the Wireless Controller Configuration layouts get "RPO2" overlays (an
RPO1 image, then one byte a pixel: 1 = replace the game's pixel outright). Only small row-interpolated erase patches and the DS3's outline (as
a mask) come from the game image; everything else is drawn here. Previews are
written next to the source PNGs.
"""
import math, os, struct, sys
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONTS = os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts")
SIZE, SS = 56, 4                      # output size, supersampling
C = SIZE * SS // 2                    # centre in supersampled pixels

# Texture hash -> PS3 button it shows (all A8 = DXT5, 56x56).
GLYPHS = {
    "27F74D7B": "cross", "180AC7D3": "circle", "C3C93545": "square",
    "08030ED7": "triangle", "F7AE7DF7": "start",
}
# What each PS3 button is on the other devices (keyboard = cellPad.c drive map).
LABELS = {
    "xbox":    {"cross": "A", "circle": "B", "square": "X", "triangle": "Y", "start": "menu"},
    "switch":  {"cross": "B", "circle": "A", "square": "Y", "triangle": "X", "start": "+"},
    "kbm":     {"cross": "SPACE", "circle": "ESC", "square": "SHIFT", "triangle": "R",
                "start": "ENTER"},
    "generic": {"cross": "S", "circle": "E", "square": "W", "triangle": "N", "start": "start"},
}


def font(px, name="arialbd.ttf"):
    return ImageFont.truetype(os.path.join(FONTS, name), int(px))


def text_centered(d, s, f, cy=C):
    l, t, r, b = d.textbbox((0, 0), s, font=f)
    d.text((C - (l + r) / 2, cy - (t + b) / 2), s, font=f, fill=255)


def ring(d, r=14.5, w=2.6):
    r, w = r * SS, w * SS
    d.ellipse((C - r, C - r, C + r, C + r), outline=255, width=int(w))


def draw_mask(variant, btn):
    """White-symbol coverage mask, supersampled."""
    m = Image.new("L", (SIZE * SS, SIZE * SS), 0)
    d = ImageDraw.Draw(m)
    lab = LABELS[variant][btn]
    if variant in ("xbox", "switch"):
        ring(d)
        if lab == "menu":                       # three bars
            for k in (-1, 0, 1):
                y = C + k * 5 * SS
                d.rounded_rectangle((C - 7 * SS, y - 1.2 * SS, C + 7 * SS, y + 1.2 * SS),
                                    radius=SS, fill=255)
        elif lab == "+":
            for (x0, y0, x1, y1) in ((-7, -1.5, 7, 1.5), (-1.5, -7, 1.5, 7)):
                d.rectangle((C + x0 * SS, C + y0 * SS, C + x1 * SS, C + y1 * SS), fill=255)
        else:
            text_centered(d, lab, font(18 * SS), C + 0.5 * SS)
    elif variant == "kbm":
        # Word keys stay near the round icon's footprint (~29px): the game puts
        # the prompt text right after it, so anything wider runs under the text.
        wide = len(lab) > 1
        hw, hh = (16, 10) if wide else (14, 13)  # keycap half-width / half-height
        bw = 2.0 if wide else 2.4
        d.rounded_rectangle((C - hw * SS, C - hh * SS, C + hw * SS, C + hh * SS),
                            radius=(4 if wide else 5) * SS, outline=255, width=int(bw * SS))
        fs = 17 if not wide else 10
        while wide and fs > 5:                  # shrink text to fit inside the cap
            l, _, r, _ = d.textbbox((0, 0), lab, font=font(fs * SS))
            if r - l <= (2 * hw - 2 * bw - 3) * SS:
                break
            fs -= 0.5
        text_centered(d, lab, font(fs * SS), C + 0.5 * SS)
    else:                                       # generic: positional diamond of dots
        if lab == "start":
            d.polygon([(C - 6 * SS, C - 9 * SS), (C + 9 * SS, C), (C - 6 * SS, C + 9 * SS)],
                      fill=255)
            return m
        pos = {"N": (0, -1), "E": (1, 0), "S": (0, 1), "W": (-1, 0)}
        for k, (dx, dy) in pos.items():
            x, y, r = C + dx * 9.5 * SS, C + dy * 9.5 * SS, 4.6 * SS
            if k == lab:
                d.ellipse((x - r - SS, y - r - SS, x + r + SS, y + r + SS), fill=255)
            else:
                d.ellipse((x - r, y - r, x + r, y + r), outline=255, width=int(1.8 * SS))
    return m


def render(variant, btn):
    m = draw_mask(variant, btn)
    glow = m.filter(ImageFilter.MaxFilter(4 * SS + 1)).filter(ImageFilter.GaussianBlur(2.2 * SS))
    glow = glow.point(lambda v: min(255, int(v * 1.25)))
    out = Image.new("RGBA", m.size, (0, 0, 0, 0))
    out.putalpha(glow)
    white = Image.new("RGBA", m.size, (255, 255, 255, 255))
    out = Image.composite(white, out, m)
    return out.resize((SIZE, SIZE), Image.LANCZOS)


def write_rpl(path, im, magic=b"RPL1"):
    im = im.convert("RGBA")
    with open(path, "wb") as f:
        f.write(magic + struct.pack("<II", im.width, im.height) + im.tobytes())


def write_rpo(path, im):
    write_rpl(path, im, b"RPO1")


def write_rpo2(path, src, low, top, rep):
    """Overlay that may also clear pixels: inside rep the pixel is replaced
    outright (alpha too) by low with top over it; elsewhere top is blended
    over the game's pixel, as in RPO1."""
    final = src.convert("RGBA").copy(); final.paste(low, (0, 0), rep); final.alpha_composite(top)
    ov = top.copy(); ov.paste(final, (0, 0), rep)
    mode = rep.point(lambda v: 1 if v >= 128 else 0)
    with open(path, "wb") as f:
        f.write(b"RPO2" + struct.pack("<II", ov.width, ov.height) + ov.tobytes() + mode.tobytes())


# ---- Default Controls screen (65B4BAF9, 1280x720) and skip bar (0715148F, 500x84)
CTRL_TEX, SKIP_TEX = "65B4BAF9_A8_1280x720", "0715148F_A8_500x84"
K = 3                                           # supersampling for screen art
MINUS = "\u2212"
# PS3 button -> label on the controls screen (None = keep the game's badge).
PAD_LABELS = {
    "xbox":    dict(L2="LT", L1="LB", R2="RT", R1="RB", L3="LS", R3="RS", start="MENU", select="VIEW"),
    "switch":  dict(L2="ZL", L1="L", R2="ZR", R1="R", L3="LS", R3="RS", start="+", select=MINUS),
    "kbm":     dict(L2="S", L1="Q", R2="W", R1="E", L3="N", R3="C", start="ENTER", select="TAB"),
    "generic": dict(L2=None, L1=None, R2=None, R1=None, L3=None, R3=None, start=None, select=None),
}
FACE_Y = {"triangle": 261, "circle": 292, "cross": 323, "square": 355}
SHOULDER = {"L2": (390, 164), "L1": (387, 195), "R2": (897, 164), "R1": (897, 196)}
ERASE = {"L2": (357, 150, 415, 178), "L1": (358, 181, 418, 209), "R2": (867, 150, 925, 178),
         "R1": (867, 182, 925, 210), "L3": (319, 324, 391, 358), "R3": (876, 462, 907, 493),
         "start": (526, 473, 564, 505), "select": (526, 506, 564, 537)}


def erase(img, src, box):
    """Hide one game icon: each row blends the pixels just left and right of it."""
    x0, y0, x1, y1 = box[0] - 2, box[1] - 2, box[2] + 2, box[3] + 2   # past the icon's shadow
    sp = src.load(); patch = Image.new("RGBA", (x1 - x0, y1 - y0)); pp = patch.load()
    for y in range(y0, y1):
        a = [(sp[x0 - 1, y][c] + sp[x0 - 2, y][c]) / 2 for c in range(4)]
        b = [(sp[x1, y][c] + sp[x1 + 1, y][c]) / 2 for c in range(4)]
        for x in range(x0, x1):
            t = (x - x0 + 0.5) / (x1 - x0)
            pp[x - x0, y - y0] = tuple(int(a[c] + (b[c] - a[c]) * t) for c in range(4))
    img.paste(patch.filter(ImageFilter.GaussianBlur(1.2)), (x0, y0))


class Art:
    """Supersampled drawing layer addressed in 1x screen coordinates."""
    def __init__(self, w, h):
        self.w, self.h = w, h
        self.im = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); self.d = ImageDraw.Draw(self.im)

    def badge(self, cx, cy, text, fs=13, h=20, minw=0, right=None, name="arialbi.ttf", r=None, pad=14):
        """White badge with black outline and text (the game's L1/R3/START style)."""
        f = font(fs * K, name)
        l, t, rr, bb = self.d.textbbox((0, 0), text, font=f)
        w = max(minw, (rr - l) / K + pad)
        if right is not None: cx = right - w / 2
        r = h / 2 if r is None else r
        box = [(cx - w / 2) * K, (cy - h / 2) * K, (cx + w / 2) * K, (cy + h / 2) * K]
        self.d.rounded_rectangle([v + 2 * K for v in box], radius=r * K, fill=(0, 0, 0, 110))
        self.d.rounded_rectangle(box, radius=r * K, fill=(255, 255, 255, 255),
                                 outline=(0, 0, 0, 255), width=2 * K)
        self.d.text((cx * K - (l + rr) / 2, cy * K - (t + bb) / 2), text, font=f, fill=(0, 0, 0, 255))

    def key(self, cx, cy, text, w=17, h=17, fs=11, right=None):
        """Square-cornered keycap badge; word keys get small text and tight padding."""
        word = len(text) > 1
        self.badge(cx, cy, text, fs=7.5 if word else fs, h=h - 2 if word else h, minw=w,
                   right=right, name="arialbd.ttf", r=3, pad=7 if word else 6)

    def done(self): return self.im.resize((self.w, self.h), Image.LANCZOS)


def draw_pad(d, variant):
    """Device picture in place of the DS3: black body, grey controls (K-scaled)."""
    B, G, L, W, D = (0, 0, 0, 255), (72, 72, 72, 255), (125, 125, 125, 255), (255, 255, 255, 255), (30, 30, 30, 255)
    k = lambda *v: [x * K for x in v]

    def ctext(x, y, t, f, fill):
        l, tt, r, bb = d.textbbox((0, 0), t, font=f)
        d.text((x * K - (l + r) / 2, y * K - (tt + bb) / 2), t, font=f, fill=fill)

    def arrow(cx, cy, s, dx, dy, fill):     # triangle pointing (dx, dy)
        px, py = -dy, dx
        pts = [(cx + dx * s, cy + dy * s), (cx - dx * s * 0.7 + px * s, cy - dy * s * 0.7 + py * s),
               (cx - dx * s * 0.7 - px * s, cy - dy * s * 0.7 - py * s)]
        d.polygon([(x * K, y * K) for x, y in pts], fill=fill)

    if variant == "kbm":                    # 60% keyboard, used keys lit
        ox, oy, u, rp, kh = 448, 222, 25.6, 29, 26
        d.rounded_rectangle(k(ox - 8, oy - 9, ox + 15 * u + 8, oy + 5 * rp + 6), radius=14 * K, fill=B)
        rows = [[("ESC", 1)] + [(c, 1) for c in "1234567890-="] + [("BKSP", 2)],
                [("TAB", 1.5)] + [(c, 1) for c in "QWERTYUIOP[]"] + [("\\", 1.5)],
                [("CAPS", 1.75)] + [(c, 1) for c in "ASDFGHJKL;'"] + [("ENTER", 2.25)],
                [("SHIFT", 2.25)] + [(c, 1) for c in "ZXCVBNM,./"] + [("RSHIFT", 2.75)],
                [("CTRL", 1.25), ("WIN", 1.25), ("ALT", 1.25), ("SPACE", 5.75), ("RALT", 1.25),
                 ("<", 1), ("^v", 1), (">", 1), ("RCTRL", 1.25)]]
        hot = set("ESC BKSP TAB Q W E R A S D I J K L ENTER SHIFT Z X C N SPACE < ^v >".split())
        for ri, row in enumerate(rows):
            x, y = ox, oy + ri * rp
            for lab, wu in row:
                x0, x1 = x + 1.5, x + wu * u - 1.5; cx = (x0 + x1) / 2
                if lab == "^v":
                    for j in (0, 1):
                        yy0 = y + j * (kh / 2 + 0.5)
                        d.rounded_rectangle(k(x0, yy0, x1, yy0 + kh / 2 - 0.5), radius=2 * K, fill=W)
                        arrow(cx, yy0 + kh / 4, 3.4, 0, 1 if j else -1, B)
                else:
                    on = lab in hot
                    d.rounded_rectangle(k(x0, y, x1, y + kh), radius=4 * K, fill=W if on else G)
                    if lab in ("<", ">"):
                        arrow(cx, y + kh / 2, 4.5, -1 if lab == "<" else 1, 0, B)
                    elif on:
                        ctext(cx, y + kh / 2, lab, font((12 if len(lab) == 1 else 8.5) * K), B)
                x += wu * u
        return
    draw_gamepad(d._image, variant)


# Gamepad picture for the controls screen. Drawn like the game's DS3: a black,
# softly shaded body with bevelled grey controls and white markings. Controls sit
# where the DS3 had them, so the game's pointer lines still reach them: the
# upper-left control (d-pad on PlayStation-style pads, left stick on Xbox and
# Nintendo pads) at (520, 292), the lower pair at (590, 358) and (700, 358), the
# face buttons at (760, 292).
def _grad(size, top, bottom):
    """Vertical gradient image (RGBA) from colour top to colour bottom."""
    w, h = size
    g = Image.new("RGBA", (1, h))
    for y in range(h):
        t = y / max(1, h - 1)
        g.putpixel((0, y), tuple(int(top[c] + (bottom[c] - top[c]) * t) for c in range(3)) + (255,))
    return g.resize((w, h))


def _paint(img, mask, top, bottom, box=None):
    """Fill mask (L, full size) with a vertical gradient spanning box (K units)."""
    x0, y0, x1, y1 = box or mask.getbbox() or (0, 0, 1, 1)
    g = Image.new("RGBA", img.size, (0, 0, 0, 0))
    g.paste(_grad((max(1, x1 - x0), max(1, y1 - y0)), top, bottom), (x0, y0))
    img.paste(g, (0, 0), mask)


ACCENT = (255, 170, 40)                 # outline colour, the game's badge orange


def _curve(pts, steps=12):
    """Closed Catmull-Rom curve through pts (K-scaled points)."""
    out, n = [], len(pts)
    for i in range(n):
        p0, p1, p2, p3 = pts[i - 1], pts[i], pts[(i + 1) % n], pts[(i + 2) % n]
        for t in [j / steps for j in range(steps)]:
            t2, t3 = t * t, t * t * t
            out.append(tuple(K * 0.5 * (2 * p1[c] + (-p0[c] + p2[c]) * t + (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * t2
                                         + (-p0[c] + 3 * p1[c] - 3 * p2[c] + p3[c]) * t3) for c in (0, 1)))
    return out


def draw_gamepad(img, variant):
    """Flat, line-art pad: dark slate body with an orange outline and an inner
    panel line, dark controls with thin light rings and bold white labels."""
    W, H = img.size
    k = lambda *v: [x * K for x in v]
    d = ImageDraw.Draw(img)
    def text(x, y, t, px, fill=(255, 255, 255, 255), name="arialbd.ttf"):
        f = font(px * K, name)
        l, tt, r, bb = d.textbbox((0, 0), t, font=f)
        d.text((x * K - (l + r) / 2, y * K - (tt + bb) / 2), t, font=f, fill=fill)
    def circle(cx, cy, r, fill=None, outline=None, width=1.0):
        d.ellipse(k(cx - r, cy - r, cx + r, cy + r), fill=fill, outline=outline,
                  width=max(1, int(round(width * K))))
    BODY, DARK, RING, LIGHT = (50, 53, 57, 255), (30, 32, 35, 255), (112, 116, 122, 255), (226, 228, 232, 255)
    ACC = ACCENT + (255,)

    # outline: flat top, raised shoulders, grips dropping down and out
    half = [(640, 199), (698, 201), (744, 204), (778, 207), (802, 215), (818, 234), (828, 266),
            (836, 306), (844, 350), (850, 394), (848, 432), (834, 456), (812, 466), (790, 459),
            (772, 438), (754, 408), (734, 380), (708, 365), (674, 358)]
    body = _curve(half + [(640, 356)] + [(1280 - x, y) for x, y in reversed(half[1:])])

    # shoulder buttons behind the body: trigger, then bumper, both outlined
    names = {"xbox": ("LT", "LB", "RT", "RB"), "switch": ("ZL", "L", "ZR", "R"),
             "generic": ("L2", "L1", "R2", "R1")}[variant]
    nb = len(body)
    bsg = 1 if sum(body[i][0] * body[(i + 1) % nb][1] - body[(i + 1) % nb][0] * body[i][1] for i in range(nb)) > 0 else -1
    for sx in (-1, 1):
        tx = 640 + sx * 128
        trig = _curve([(tx - 19, 194), (tx - 18, 160), (tx - 9, 151), (tx + 10, 151), (tx + 18, 158), (tx + 19, 194)], 8)
        d.polygon(trig, fill=(70, 74, 80, 255)); d.line(trig + trig[:1], fill=ACC, width=int(1.4 * K), joint="curve")
        text(tx, 170, names[0 if sx < 0 else 2], 11)
        # bumper: a little wider than the trigger, its top bulging out, tilted
        # with the shoulder; its lower edge tucks under the body
        bx, by, th = 640 + sx * 128, 198, math.radians(sx * 9)
        rot = lambda dx, dy: (bx + dx * math.cos(th) - dy * math.sin(th), by + dx * math.sin(th) + dy * math.cos(th))
        shp = [(-21, 10), (-24, 0), (-22, -9), (-13, -15), (0, -17), (13, -15), (22, -9), (24, 0), (21, 10), (0, 12)]
        bump = _curve([rot(dx, dy) for dx, dy in shp], 10)
        bm = Image.new("L", img.size, 0); ImageDraw.Draw(bm).polygon(bump, fill=255)
        _paint(img, bm, (100, 104, 111), (48, 51, 56))
        d.line(bump + bump[:1], fill=ACC, width=int(1.4 * K), joint="curve")
        hl = ImageChops.subtract(bm, ImageChops.offset(bm, 0, 2 * K)).filter(ImageFilter.GaussianBlur(0.8 * K))
        img.alpha_composite(Image.merge("RGBA", (hl.point(lambda v: 255),) * 3 + (hl.point(lambda v: v * 0.3),)))
        mx, my = rot(0, -5)
        text(mx, my, names[1 if sx < 0 else 3], 10, (245, 245, 245, 255))

    # body, its outline, and the inner panel line around the grips
    d.polygon(body, fill=BODY)
    d.line(body + body[:1], fill=ACC, width=int(2.2 * K), joint="curve")
    # inner panel line: the outline pulled 9 px inwards, only below the face
    n = len(body)
    area = sum(body[i][0] * body[(i + 1) % n][1] - body[(i + 1) % n][0] * body[i][1] for i in range(n))
    sgn = 1 if area > 0 else -1
    runs, cur = [], []
    for i in range(n):
        (x0, y0), (x1, y1) = body[i - 1], body[(i + 1) % n]
        tx, ty = x1 - x0, y1 - y0; ln = (tx * tx + ty * ty) ** 0.5 or 1
        nx, ny = -ty / ln * sgn, tx / ln * sgn          # inward normal
        x, y = body[i][0] + nx * 9 * K, body[i][1] + ny * 9 * K
        if y > 296 * K: cur.append((x, y))
        elif cur: runs.append(cur); cur = []
    if cur: runs.append(cur)
    if len(runs) > 1 and body[0][1] > 296 * K: runs[0] = runs.pop() + runs[0]   # joined across the start
    for r in runs:
        d.line(r, fill=ACC[:3] + (190,), width=int(1.1 * K), joint="curve")

    def stick(cx, cy, lab):
        circle(cx, cy, 25, fill=DARK, outline=RING, width=1.2)
        circle(cx, cy, 18, outline=LIGHT, width=1.4)
        circle(cx, cy, 14, outline=(150, 153, 158, 255), width=1.0)
        text(cx, cy, lab, 10)

    def dpad(cx, cy):
        arm, half_w = 22, 8
        cross = [(cx - half_w, cy - arm), (cx + half_w, cy - arm), (cx + half_w, cy - half_w), (cx + arm, cy - half_w),
                 (cx + arm, cy + half_w), (cx + half_w, cy + half_w), (cx + half_w, cy + arm), (cx - half_w, cy + arm),
                 (cx - half_w, cy + half_w), (cx - arm, cy + half_w), (cx - arm, cy - half_w), (cx - half_w, cy - half_w)]
        circle(cx, cy, 27, fill=(42, 45, 49, 255))
        pk = [(x * K, y * K) for x, y in cross]
        d.polygon(pk, fill=DARK); d.line(pk + pk[:1], fill=LIGHT, width=int(1.4 * K), joint="curve")

    def face(cx, cy, labels):                    # top, right, bottom, left
        for lab, (dx, dy) in zip(labels, ((0, -21), (21, 0), (0, 21), (-21, 0))):
            x, y = cx + dx, cy + dy
            circle(x, y, 12, fill=DARK, outline=RING, width=1.0)
            if lab: text(x, y + 0.5, lab, 15)
            else: circle(x, y, 4, fill=LIGHT)

    def small(cx, cy, icon=None):
        circle(cx, cy, 8, fill=DARK, outline=RING, width=1.0)
        if icon == "menu":
            for yy in (-2.5, 0, 2.5): d.line(k(cx - 3.5, cy + yy, cx + 3.5, cy + yy), fill=LIGHT, width=K)
        elif icon == "view":
            for o in (0, 2.5): d.rectangle(k(cx - 4 + o, cy - 3.5 + o, cx + 0.5 + o, cy + 0.5 + o), outline=LIGHT, width=K)
        elif icon == "minus": d.line(k(cx - 4, cy, cx + 4, cy), fill=LIGHT, width=int(1.6 * K))
        elif icon == "plus":
            d.line(k(cx - 4, cy, cx + 4, cy), fill=LIGHT, width=int(1.6 * K)); d.line(k(cx, cy - 4, cx, cy + 4), fill=LIGHT, width=int(1.6 * K))
        elif icon == "capture": circle(cx, cy, 3, outline=LIGHT, width=1.0)

    def home(cx, cy, r=12):                      # white button, a plain ring on it
        circle(cx, cy, r, fill=LIGHT)
        circle(cx, cy, r * 0.5, outline=DARK, width=2.0)

    if variant == "generic":                     # PlayStation-style layout
        dpad(522, 262); face(758, 262, ("", "", "", "")); stick(588, 324, "L"); stick(692, 324, "R")
        small(610, 240, "view"); small(670, 240, "menu"); home(640, 282, 10)
    else:
        stick(522, 260, "L"); dpad(590, 322); stick(690, 322, "R")
        face(758, 260, "YBAX" if variant == "xbox" else "XABY")
        if variant == "xbox":
            home(640, 228); small(608, 262, "view"); small(672, 262, "menu")
        else:
            small(606, 236, "minus"); small(674, 236, "plus")
            small(610, 270, "capture"); home(670, 270, 9)


# The game's pointer lines (white, dark centre) run from the labels to the DS3.
# They are filled over and drawn again to where each control is on the new pad.
OLD_LINES = [(414, 158, 509, 166), (420, 189, 500, 197), (772, 158, 865, 166), (779, 189, 864, 197),
             (415, 288, 423, 364), (415, 288, 491, 296), (415, 356, 563, 364), (384, 322, 421, 330),
             (829, 289, 866, 297), (856, 289, 866, 311), (858, 303, 885, 311),
             (691, 382, 701, 461), (693, 453, 866, 461)]
# where each line ends on the pad: (left upper, left lower) for the bracket that
# points at the steering controls, then the face buttons and the right stick
PAD_TARGETS = {
    "generic": dict(lup=(495, 262), llow=(561, 324), face=(793, 262), r3=(692, 351)),
    "pad":     dict(lup=(497, 260), llow=(563, 322), face=(793, 260), r3=(690, 349)),
}


def fill_holes(src, hole, premul=False):
    """Fill the masked pixels of src from their surroundings (push-pull pyramid).
    premul: average colour weighted by alpha, for see-through textures."""
    import numpy as np
    a = np.asarray(src.convert("RGBA"), dtype=np.float64)
    if premul: a[..., :3] *= a[..., 3:] / 255
    w = (np.asarray(hole, dtype=np.float64) < 128).astype(np.float64)
    levels = [(a * w[..., None], w)]
    while min(levels[-1][1].shape) > 2:
        c, ww = levels[-1]
        h2, w2 = c.shape[0] // 2 * 2, c.shape[1] // 2 * 2
        c, ww = c[:h2, :w2], ww[:h2, :w2]
        c = c.reshape(h2 // 2, 2, w2 // 2, 2, 4).sum((1, 3)); ww = ww.reshape(h2 // 2, 2, w2 // 2, 2).sum((1, 3))
        levels.append((c, ww))
    def upscale(c, shape):                     # bilinear, so the fill has no blocks
        chans = [np.asarray(Image.fromarray(c[..., i].astype(np.float32), "F")
                            .resize((shape[1], shape[0]), Image.BILINEAR)) for i in range(4)]
        return np.stack(chans, -1).astype(np.float64)
    col = levels[-1][0] / np.maximum(levels[-1][1], 1e-9)[..., None]
    for c, ww in reversed(levels[:-1]):
        up = upscale(col, c.shape)
        t = np.clip(ww, 0, 1)[..., None]
        col = c / np.maximum(ww, 1e-9)[..., None] * t + up * (1 - t)
    # a little streaky grain, so the fill is not smoother than the brushed backdrop
    rng = np.random.default_rng(3)
    g = Image.fromarray((rng.random((col.shape[0] // 2, col.shape[1] // 10)) * 255).astype(np.uint8), "L")
    g = np.asarray(g.resize((col.shape[1], col.shape[0]), Image.BICUBIC).rotate(-20, Image.BICUBIC), np.float64)
    if premul: col[..., :3] /= np.maximum(col[..., 3:], 1e-3) / 255
    col[..., :3] += ((g - 128) * 0.04)[..., None]
    out = Image.fromarray(np.clip(col, 0, 255).astype(np.uint8), "RGBA")
    return out.filter(ImageFilter.GaussianBlur(0.6))


def pointers(d, paths, ends):
    """Pointer lines in the game's style (white, dark centre), K-scaled; paths
    and the dots at their ends are in 1x units. Each layer is drawn for every
    path before the next, so lines that meet join cleanly."""
    pk = [[(x * K, y * K) for x, y in p] for p in paths]
    for fill, wd in (((0, 0, 0, 110), 7), ((255, 255, 255, 255), 5), ((0, 0, 0, 255), 1.2)):
        for p in pk: d.line(p, fill=fill, width=max(1, int(wd * K)), joint="curve")
    for x, y in ends:
        d.ellipse([(x - 4.5) * K, (y - 4.5) * K, (x + 4.5) * K, (y + 4.5) * K], fill=(255, 255, 255, 255), outline=(0, 0, 0, 255), width=K)
        d.ellipse([(x - 1.6) * K, (y - 1.6) * K, (x + 1.6) * K, (y + 1.6) * K], fill=(0, 0, 0, 255))


def ds3_splash(src):
    """Mask of the DS3 and its white splash, spatter dots included."""
    w, h = src.size
    box = (420, 128, 880, 452)
    sp = src.load()
    m = Image.new("L", (w, h), 0); mp = m.load()
    for y in range(box[1], box[3]):
        for x in range(box[0], box[2]):
            r, g, b, _ = sp[x, y]
            if min(r, g, b) > 170 or max(r, g, b) < 100: mp[x, y] = 255
    # the splash is the part joined to the pad's middle; other light things in
    # the box are the label strips (kept) or loose spatter (small, taken)
    ImageDraw.floodfill(m, (640, 300), 128)
    main = m.point(lambda v: 255 if v == 128 else 0)
    rest = m.point(lambda v: 255 if v == 255 else 0)
    light = Image.new("L", (w, h), 0); lp = light.load()      # spatter is white, never dark art
    for y in range(box[1], box[3]):
        for x in range(box[0], box[2]):
            if min(sp[x, y][:3]) > 170: lp[x, y] = 255
    rest = ImageChops.multiply(rest, light)
    big = rest.filter(ImageFilter.MinFilter(7)).filter(ImageFilter.MaxFilter(11))
    spatter = ImageChops.subtract(rest, big)
    clip = Image.new("L", (w, h), 0); ImageDraw.Draw(clip).rectangle((430, 142, 870, 452), fill=255)
    spatter = ImageChops.multiply(spatter, clip)
    out = ImageChops.lighter(main.filter(ImageFilter.MaxFilter(7)), spatter.filter(ImageFilter.MaxFilter(5)))
    return out


def rough_splash(m, seed=7):
    """White torn-paper patch (alpha mask) around mask m, like the game's splashes."""
    import random
    rnd = random.Random(seed)
    w, h = m.size
    noise = Image.new("L", (w // 3, h // 3))
    noise.putdata([rnd.randint(0, 255) for _ in range(noise.width * noise.height)])
    noise = noise.resize((w, h), Image.BICUBIC).filter(ImageFilter.GaussianBlur(2))
    m = m.filter(ImageFilter.GaussianBlur(6))
    m = ImageChops.add(m, noise.point(lambda v: (v - 128) * 0.9 + 128), scale=1.0, offset=-128)
    return m.point(lambda v: 255 if v > 128 else 0).filter(ImageFilter.GaussianBlur(0.7))


# The same DS3 picture is in three textures: the loading screen shown before
# the first race (65B4BAF9, on a beach backdrop) and the Options > Wireless
# Controller Configuration screen (see-through, 49 px lower): 2F274C5B for
# layouts 1 and 2, 15C72F17 for layout 3, whose left column is tilt steering.
# Everything is drawn in the loading screen's coordinates.
LAYOUTS = {
    "load": dict(dy=0, l3y=339, l3box=(319, 324, 391, 358), brk=331, arrows=True,
                 conn=(384, 322, 421, 330)),
    "menu": dict(dy=49, l3y=339, l3box=(319, 324, 391, 358), brk=331, arrows=True,
                 conn=(384, 322, 421, 330)),
    "tilt": dict(dy=49, l3y=323, l3box=(319, 308, 391, 342), brk=292, arrows=False,
                 conn=(380, 288, 421, 296)),
}
CONFIG_TEX = {"2F274C5B_A8_1280x720": "menu", "15C72F17_A8_1280x720": "tilt"}


def _shift(im, dy):
    """im moved up by dy pixels (down for negative dy); uncovered rows clear."""
    if not dy: return im
    out = Image.new(im.mode, im.size, 0)
    out.paste(im, (0, -dy))
    return out


def controls_overlay(variant, src, layout="load", parts=False, splash=None):
    """The device picture for the controls screens. parts=True returns
    (low, top, rep) for an RPO2 overlay: low holds the erased and filled
    pixels, which replace the game's inside the mask rep; top is drawn over.
    splash: the DS3 splash mask in loading-screen coordinates (found on the
    loading screen; on a see-through copy its clear pixels look like the DS3)."""
    L = LAYOUTS[layout]
    src = _shift(src.convert("RGBA"), L["dy"])
    w, h = src.size
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    lab = PAD_LABELS[variant]
    erase_boxes = []
    for name, bx in ERASE.items():
        if lab[name] is not None: erase_boxes.append(L["l3box"] if name == "L3" else bx)
    for y in FACE_Y.values(): erase_boxes.append((895, y - 15, 928, y + 15))
    if variant == "kbm" and L["arrows"]:     # steer / rotate arrows become A D
        erase_boxes += [(346, 232, 389, 256), (346, 263, 389, 287)]
    # 1) erase the icons this variant redraws
    for bx in erase_boxes: erase(img, src, bx)
    # the DS3, its splash and its pointer lines go: filled from the picture with
    # the icons already erased, so nothing of them bleeds into the fill
    base = src.copy(); base.alpha_composite(img)
    hole = Image.new("L", (w, h), 0); hd = ImageDraw.Draw(hole)
    for x0, y0, x1, y1 in [b for b in OLD_LINES if b != (384, 322, 421, 330)] + [L["conn"]]:
        hd.rectangle((x0 - 3, y0 - 1, x1 + 3, y1 + 1), fill=255)
    sp = splash if splash is not None else ds3_splash(src)
    hole.paste(255, (0, 0), sp)
    img.paste(fill_holes(base, hole, premul=bool(L["dy"])), (0, 0), hole)
    if L["dy"]:     # see-through config screen: the DS3 and its splash go clear
        img.paste((0, 0, 0, 0), (0, 0), sp)
    # erase the icons again from the picture without lines, so no line is
    # smeared into an erased icon
    clean = src.copy(); clean.alpha_composite(img)
    for bx in erase_boxes: erase(img, clean, bx)
    repm = hole.copy(); rd = ImageDraw.Draw(repm)
    for x0, y0, x1, y1 in erase_boxes: rd.rectangle((x0 - 2, y0 - 2, x1 + 1, y1 + 1), fill=255)
    low, img = img, Image.new("RGBA", (w, h), (0, 0, 0, 0))   # what goes over it
    # 2) white halo over the DS3 (its rough white rim stays) + the new device in it
    dev = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); draw_pad(ImageDraw.Draw(dev), variant)
    dev = dev.resize((w, h), Image.LANCZOS)
    # a torn-paper splash in the device's own shape, then the device
    base = dev.getchannel("A").point(lambda v: 255 if v > 20 else 0).filter(ImageFilter.MaxFilter(19))
    sm = rough_splash(base)
    white = Image.new("L", (w, h), 255)
    img.alpha_composite(Image.merge("RGBA", (white, white, white, sm)))
    img.alpha_composite(dev)
    if variant != "kbm":
        ln = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); ld = ImageDraw.Draw(ln)
        t = PAD_TARGETS["generic" if variant == "generic" else "pad"]
        ly, lo = t["lup"][1], t["llow"][1]
        paths = [[(416, 162), (497, 162)], [(422, 193), (494, 194)],
                 [(863, 162), (783, 162)], [(862, 193), (786, 194)],
                 [(392, L["brk"]), (419, L["brk"]), (419, min(ly, L["brk"])), t["lup"]],
                 [(419, L["brk"])] * (L["brk"] < lo) + [(419, lo), t["llow"]],
                 [(883, 307), (861, 307), (861, t["face"][1]), t["face"]],
                 [(864, 457), (t["r3"][0], 457), t["r3"]]]
        pointers(ld, paths, ends=[p[-1] for p in paths])
        img.alpha_composite(ln.resize((w, h), Image.LANCZOS))
    a = Art(w, h)
    top = _badges(img, a, variant, lab, w, h, L)
    dy = L["dy"]
    if parts:
        return _shift(low, -dy), _shift(top, -dy), _shift(repm, -dy)
    low.alpha_composite(top)
    return _shift(low, -dy)


def _badges(img, a, variant, lab, w, h, L):
    # 3) new badges
    kb = variant == "kbm"
    if lab["L2"] is not None:
        for name, (cx, cy) in SHOULDER.items():
            if kb: a.key(cx, cy, lab[name], w=19, h=18, fs=12)
            else: a.badge(cx, cy, lab[name], minw=40)
        for cx in (343, 377):
            if kb: a.key(cx + 3, L["l3y"], lab["L3"], w=18, h=18, fs=12)
            else: a.badge(cx, L["l3y"], lab["L3"], fs=11, h=27, minw=27)
        if kb: a.key(891, 477, lab["R3"], w=18, h=18, fs=12)
        else: a.badge(891, 477, lab["R3"], fs=11, h=27, minw=27)
    if lab["start"] is not None and kb:
        for name, cy in (("start", 489), ("select", 521)):
            a.key(0, cy, lab[name], right=563)
    elif lab["start"] is not None:
        for name, cy in (("start", 489), ("select", 521)):
            t = lab[name]
            a.badge(0, cy, t, fs=17 if len(t) == 1 else 10, h=22, minw=28, right=563,
                    name="arialbd.ttf", r=6)
    if kb and L["arrows"]:
        for cy in (244, 275):
            a.key(358, cy, "A"); a.key(379, cy, "D")
    if kb:
        for btn, cy in FACE_Y.items():      # right-aligned so they never cover the text
            a.key(0, cy, LABELS["kbm"][btn], w=18, h=18, fs=12, right=927)
    img.alpha_composite(a.done())
    if not kb:
        for btn, cy in FACE_Y.items():
            img.alpha_composite(render(variant, btn).resize((40, 40), Image.LANCZOS), (891, cy - 20))
    return img


def skip_overlay(variant, src):
    """'Press X to Skip': a dark disc over the game's cross, then this device's glyph."""
    w, h = src.size
    img = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); d = ImageDraw.Draw(img)
    cx, cy, hw = 232, 38, (27 if variant == "kbm" else 19)
    d.rounded_rectangle([(cx - hw) * K, (cy - 19) * K, (cx + hw) * K, (cy + 19) * K],
                        radius=19 * K, fill=(0, 0, 0, 255))
    img = img.resize((w, h), Image.LANCZOS).filter(ImageFilter.GaussianBlur(0.8))
    img.alpha_composite(render(variant, "cross"), (cx - SIZE // 2, cy - SIZE // 2))
    return img


# SELECT badges: the "reset to track" prompt strip (886ADE89, badge tilted ~6.5
# degrees) and the invite/message icon (09EF4679). Generic pads get BACK here, as
# the game's SELECT word is wrong for every non-PlayStation device.
RESET_TEX, MAIL_TEX = "886ADE89_A8_600x100", "09EF4679_A8_120x84"
RESET2_TEX = "69B3222F_A8_600x100"   # the same prompt in split screen: a shorter strip
SELECT_LABEL = {"xbox": "VIEW", "switch": MINUS, "kbm": "TAB", "generic": "BACK"}


def select_badge(variant, w, h, cx, cy, bw, bh, angle=0.0, r=7, line=2.6):
    """Black badge with a white rim and this device's select label, as in the game art."""
    S = 6
    lay = Image.new("RGBA", (w * S, h * S), (0, 0, 0, 0)); d = ImageDraw.Draw(lay)
    box = [(cx - bw / 2) * S, (cy - bh / 2) * S, (cx + bw / 2) * S, (cy + bh / 2) * S]
    d.rounded_rectangle([box[0] - 2 * S, box[1] - 2 * S, box[2] + 2 * S, box[3] + 2 * S],
                        radius=(r + 2) * S, fill=(0, 0, 0, 255))
    d.rounded_rectangle(box, radius=r * S, fill=(0, 0, 0, 255), outline=(255, 255, 255, 255),
                        width=int(line * S))
    t = SELECT_LABEL[variant]
    fs = bh * (0.95 if t == MINUS else 0.5)
    while fs > 4:                               # fit inside the rim
        f = font(fs * S); l, tt, rr, bb = d.textbbox((0, 0), t, font=f)
        if rr - l <= (bw - 2 * line - 6) * S: break
        fs -= 0.5
    if t == MINUS:                              # a font minus is too thin at this size
        hw, hh = bh * 0.38, max(1.6, bh * 0.085)
        d.rounded_rectangle([(cx - hw) * S, (cy - hh) * S, (cx + hw) * S, (cy + hh) * S],
                            radius=hh * S, fill=(255, 255, 255, 255))
    else:
        d.text((cx * S - (l + rr) / 2, cy * S - (tt + bb) / 2), t, font=f, fill=(255, 255, 255, 255))
    if angle:
        lay = lay.rotate(angle, resample=Image.BICUBIC, center=(cx * S, cy * S))
    return lay.resize((w, h), Image.LANCZOS)


def reset_overlay(variant, src):
    return select_badge(variant, *src.size, 149, 45.5, 68, 34, angle=6.5)


def reset2_overlay(variant, src):
    return select_badge(variant, *src.size, 151, 45.5, 68, 34, angle=6.5)


def mail_overlay(variant, src):
    return select_badge(variant, *src.size, 72, 57, 56, 22, r=4, line=2.2)


# ---- Photo Mode panel (ED8AEF13: shoulder badges and face icons; 1C62FDCD:
# the Toggle Overlay strip's Square) and the Wireless Controller Options d-pad
# picture (EF652AC9). All see-through, so these are RPO2 parts (low, top, rep).
PHOTO_SHOULDER = {"L1": (269.5, 92), "L2": (325.5, 92), "R1": (269.5, 122), "R2": (325.5, 122)}
PHOTO_FACE = {"triangle": ((308, 234, 337, 261), 247.5), "circle": ((309, 284, 338, 314), 299),
              "cross": ((312, 318, 336, 343), 330.5)}


def _clear_parts(src, boxes):
    w, h = src.size
    rep = Image.new("L", (w, h), 0); rd = ImageDraw.Draw(rep)
    for b in boxes: rd.rectangle(b, fill=255)
    return Image.new("RGBA", (w, h), (0, 0, 0, 0)), rep


def photo_overlay(variant, src):
    w, h = src.size
    lab = PAD_LABELS[variant]
    boxes = [(b[0] - 1, b[1] - 1, b[2] + 1, b[3] + 1) for b, _ in PHOTO_FACE.values()]
    if lab["L1"] is not None: boxes += [(242, 77, 353, 138)]
    low, rep = _clear_parts(src, boxes)
    a = Art(w, h)
    if lab["L1"] is not None:
        for name, (cx, cy) in PHOTO_SHOULDER.items():
            if variant == "kbm": a.key(cx, cy, lab[name], w=21, h=21, fs=13)
            else: a.badge(cx, cy, lab[name], fs=13, h=22, minw=44)
    top = a.done()
    for btn, (b, cy) in PHOTO_FACE.items():
        g = render(variant, btn).resize((52, 52), Image.LANCZOS)
        top.alpha_composite(g, (int(round((b[0] + b[2]) / 2 - 26)), int(round(cy - 26))))
    return low, top, rep


def toggle_overlay(variant, src):
    w, h = src.size
    box = (315, 38, 337, 61)
    low = Image.new("RGBA", (w, h), (0, 0, 0, 0)); erase(low, src, box)
    rep = Image.new("L", (w, h), 0); ImageDraw.Draw(rep).rectangle((box[0] - 2, box[1] - 2, box[2] + 1, box[3] + 1), fill=255)
    cx, cy = 326, 49.5
    if variant == "kbm":
        a = Art(w, h); a.key(cx, cy, LABELS["kbm"]["square"]); return low, a.done(), rep
    a = Art(w, h); bw = 19
    a.d.rounded_rectangle([(cx - bw / 2) * K, (cy - bw / 2) * K, (cx + bw / 2) * K, (cy + bw / 2) * K],
                          radius=4 * K, fill=(255, 255, 255, 255), outline=(0, 0, 0, 255), width=2 * K)
    top = a.done()
    m = draw_mask(variant, "square")              # the symbol, in black, inside the box
    c = m.width // 2; r = 16 * SS
    m = m.crop((c - r, c - r, c + r, c + r)).resize((15, 15), Image.LANCZOS)
    sym = Image.new("RGBA", m.size, (0, 0, 0, 255)); sym.putalpha(m)
    top.alpha_composite(sym, (int(round(cx - 7.5)), int(round(cy - 7.5))))
    return low, top, rep


def dpad_overlay(variant, src):
    """The DS3's four d-pad pieces become a one-piece cross (arrow keys on kbm)."""
    import numpy as np
    w, h = src.size
    a = np.asarray(src.convert("RGBA")).astype(int)
    m = np.zeros((h, w), np.uint8)
    win = a[20:135, 120:240]
    m[20:135, 120:240] = ((win[..., 3] > 120) & (win[..., :3].min(-1) > 170)) * 255
    hole = Image.fromarray(m, "L").filter(ImageFilter.MaxFilter(9))
    low = fill_holes(src, hole, premul=True)
    cx, cy, ang = 182, 77, -9
    art = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); d = ImageDraw.Draw(art)
    def poly(pts, **kw):
        ca, sa = math.cos(math.radians(ang)), math.sin(math.radians(ang))
        d.polygon([((cx + x * ca - y * sa) * K, (cy + x * sa + y * ca) * K) for x, y in pts], **kw)
    W_, B_ = (246, 246, 246, 255), (0, 0, 0, 255)
    if variant == "kbm":                          # inverted-T arrow keys
        for kx, ky, arr in ((0, -16, "u"), (-31, 16, "l"), (0, 16, "d"), (31, 16, "r")):
            s_ = 14
            poly([(kx - s_ - 2, ky - s_ - 2), (kx + s_ + 2, ky - s_ - 2), (kx + s_ + 2, ky + s_ + 2), (kx - s_ - 2, ky + s_ + 2)], fill=B_)
            poly([(kx - s_, ky - s_), (kx + s_, ky - s_), (kx + s_, ky + s_), (kx - s_, ky + s_)], fill=W_)
            t = {"u": [(0, -6), (6, 4), (-6, 4)], "d": [(0, 6), (6, -4), (-6, -4)],
                 "l": [(-6, 0), (4, -6), (4, 6)], "r": [(6, 0), (-4, -6), (-4, 6)]}[arr]
            poly([(kx + x, ky + y) for x, y in t], fill=B_)
    else:
        L_, H_ = 45, 14
        cross = [(-H_, -L_), (H_, -L_), (H_, -H_), (L_, -H_), (L_, H_), (H_, H_), (H_, L_),
                 (-H_, L_), (-H_, H_), (-L_, H_), (-L_, -H_), (-H_, -H_)]
        poly([(x * 1.06, y * 1.06) for x, y in cross], fill=B_)
        poly(cross, fill=W_)
        up = [(0, -36), (7, -26), (-7, -26)]      # a small arrow on each arm
        for rot in range(4):
            poly([{0: (x, y), 1: (-y, x), 2: (-x, -y), 3: (y, -x)}[rot] for x, y in up],
                 fill=(60, 60, 60, 255))
        d.ellipse(((cx - 6) * K, (cy - 6) * K, (cx + 6) * K, (cy + 6) * K), outline=(150, 150, 150, 255), width=2 * K)
    top = art.resize((w, h), Image.LANCZOS)
    return low, top, hole


RPO2_TEX = {"ED8AEF13_A8_388x432": photo_overlay, "1C62FDCD_A8_388x432": toggle_overlay,
            "EF652AC9_A8_512x272": dpad_overlay}


def overlays(src_dir, outs):
    n = 0
    for tex, fn in ((CTRL_TEX, controls_overlay), (SKIP_TEX, skip_overlay),
                    (RESET_TEX, reset_overlay), (RESET2_TEX, reset2_overlay), (MAIL_TEX, mail_overlay)):
        p = os.path.join(src_dir, tex + ".png")
        if not os.path.exists(p):
            print("no overlay for", tex, "- missing", p); continue
        src = Image.open(p).convert("RGBA")
        for variant in LABELS:
            im = fn(variant, src)
            for o in outs:
                write_rpo(os.path.join(o, f"{tex}_{variant}.rpl"), im)
            prev = src.copy(); prev.alpha_composite(im)
            prev.save(os.path.join(src_dir, f"preview_{tex}_{variant}.png")); n += 1
    # the configuration screen's see-through copies: RPO2, so the DS3's white
    # splash can be cleared where the new device's splash does not reach
    lp = os.path.join(src_dir, CTRL_TEX + ".png")
    splash = ds3_splash(Image.open(lp).convert("RGBA")) if os.path.exists(lp) else None
    for tex, layout in CONFIG_TEX.items():
        if splash is None: print("config overlays need", lp); break
        p = os.path.join(src_dir, tex + ".png")
        if not os.path.exists(p):
            print("no overlay for", tex, "- missing", p); continue
        src = Image.open(p).convert("RGBA")
        for variant in LABELS:
            low, top, rep = controls_overlay(variant, src, layout, parts=True, splash=splash)
            for o in outs:
                write_rpo2(os.path.join(o, f"{tex}_{variant}.rpl"), src, low, top, rep)
            prev = Image.new("RGBA", src.size, (70, 70, 70, 255)); fin = src.copy()
            fin.paste(low, (0, 0), rep); fin.alpha_composite(top); prev.alpha_composite(fin)
            prev.save(os.path.join(src_dir, f"preview_{tex}_{variant}.png")); n += 1
    for tex, fn in RPO2_TEX.items():
        p = os.path.join(src_dir, tex + ".png")
        if not os.path.exists(p):
            print("no overlay for", tex, "- missing", p); continue
        src = Image.open(p).convert("RGBA")
        for variant in LABELS:
            low, top, rep = fn(variant, src)
            for o in outs:
                write_rpo2(os.path.join(o, f"{tex}_{variant}.rpl"), src, low, top, rep)
            prev = Image.new("RGBA", src.size, (70, 70, 70, 255)); fin = src.copy()
            fin.paste(low, (0, 0), rep); fin.alpha_composite(top); prev.alpha_composite(fin)
            prev.save(os.path.join(src_dir, f"preview_{tex}_{variant}.png")); n += 1
    print(f"{n} overlays (previews in {src_dir})")


def main():
    outs = [os.path.join(ROOT, "assets", "textures"), os.path.join(ROOT, "build", "textures")]
    for o in outs:
        os.makedirs(o, exist_ok=True)
    args = sys.argv[1:]
    if "--src" in args:
        i = args.index("--src"); overlays(args[i + 1], outs); del args[i:i + 2]
    sheet = Image.new("RGBA", (SIZE * len(GLYPHS), SIZE * len(LABELS)), (90, 90, 90, 255))
    for vi, variant in enumerate(LABELS):
        for gi, (h, btn) in enumerate(GLYPHS.items()):
            im = render(variant, btn)
            for o in outs:
                write_rpl(os.path.join(o, f"{h}_A8_{SIZE}x{SIZE}_{variant}.rpl"), im)
            sheet.alpha_composite(im, (gi * SIZE, vi * SIZE))
    if args:
        sheet.resize((sheet.width * 3, sheet.height * 3), Image.NEAREST).save(args[0])
    print(f"{len(LABELS) * len(GLYPHS)} glyphs ->", ", ".join(outs))


if __name__ == "__main__":
    main()
