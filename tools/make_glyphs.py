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
Skip" bar. Only small row-interpolated erase patches and the DS3's outline (as
a mask) come from the game image; everything else is drawn here. Previews are
written next to the source PNGs.
"""
import os, struct, sys
from PIL import Image, ImageDraw, ImageFilter, ImageFont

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
    x0, y0, x1, y1 = box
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
        hot = set("ESC BKSP TAB Q W E R A S D I J K L ENTER SHIFT Z X C N SPACE 1 2 < ^v >".split())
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
    # Gamepad outline shared by all pads: triggers, bumpers, body, grips.
    for x0 in (502, 716):
        d.rounded_rectangle(k(x0, 153, x0 + 62, 186), radius=11 * K, fill=G if variant == "xbox" else B)
    for x0 in (478, 690):
        d.rounded_rectangle(k(x0, 178, x0 + 112, 204), radius=12 * K, fill=B)
    d.rounded_rectangle(k(462, 192, 818, 322), radius=66 * K, fill=B)
    d.ellipse(k(446, 240, 592, 432), fill=B); d.ellipse(k(688, 240, 834, 432), fill=B)
    d.polygon(k(540, 300, 740, 300, 708, 372, 572, 372), fill=B)

    def stick(cx, cy):
        d.ellipse(k(cx - 31, cy - 31, cx + 31, cy + 31), fill=G)
        d.ellipse(k(cx - 22, cy - 22, cx + 22, cy + 22), fill=L)

    def dpad(cx, cy):
        d.ellipse(k(cx - 30, cy - 30, cx + 30, cy + 30), fill=D)
        for a, b, c, e in ((-7, -24, 7, 24), (-24, -7, 24, 7)):
            d.rounded_rectangle(k(cx + a, cy + b, cx + c, cy + e), radius=3 * K, fill=L)

    def face(cx, cy, labels):               # top, right, bottom, left
        d.ellipse(k(cx - 38, cy - 38, cx + 38, cy + 38), fill=D)
        for lab, (dx, dy) in zip(labels, ((0, -22), (22, 0), (0, 22), (-22, 0))):
            x, y = cx + dx, cy + dy
            d.ellipse(k(x - 12, y - 12, x + 12, y + 12), fill=G)
            if lab: ctext(x, y, lab, font(14 * K), W)
            else: d.ellipse(k(x - 5, y - 5, x + 5, y + 5), fill=W)

    if variant == "xbox":
        stick(530, 262); dpad(598, 342); stick(682, 342); face(752, 262, "YBAX")
        d.ellipse(k(626, 200, 654, 228), fill=L)
        for cx in (608, 672):
            d.rounded_rectangle(k(cx - 9, 248, cx + 9, 262), radius=6 * K, fill=G)
    elif variant == "switch":
        stick(530, 262); dpad(598, 342); stick(682, 342); face(752, 262, "XABY")
        ctext(606, 232, MINUS, font(22 * K), L); ctext(674, 232, "+", font(22 * K), L)
        d.ellipse(k(651, 262, 669, 280), fill=G)
        d.rounded_rectangle(k(611, 262, 629, 280), radius=3 * K, fill=G)
    else:                                   # generic: d-pad and dots on top, sticks below
        dpad(528, 270); face(752, 270, ("", "", "", "")); stick(592, 356); stick(688, 356)
        for cx in (612, 668):
            d.rounded_rectangle(k(cx - 10, 262, cx + 10, 274), radius=6 * K, fill=G)


def controls_overlay(variant, src):
    w, h = src.size
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    lab = PAD_LABELS[variant]
    # 1) erase the icons this variant redraws
    for name, bx in ERASE.items():
        if lab[name] is not None: erase(img, src, bx)
    for y in FACE_Y.values(): erase(img, src, (895, y - 15, 928, y + 15))
    if variant == "kbm":                    # steer / rotate arrows become A D
        erase(img, src, (346, 232, 389, 256)); erase(img, src, (346, 263, 389, 287))
    # 2) white halo over the DS3 (its rough white rim stays) + the new device in it
    dev = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0)); draw_pad(ImageDraw.Draw(dev), variant)
    dev = dev.resize((w, h), Image.LANCZOS)
    sp = src.load(); m = Image.new("L", (w, h), 0); mp = m.load()
    for y in range(140, 445):
        for x in range(425, 860):
            if max(sp[x, y][:3]) < 95: mp[x, y] = 255
    m = m.filter(ImageFilter.MaxFilter(9)).filter(ImageFilter.MinFilter(3))
    dm = dev.getchannel("A").point(lambda v: 255 if v > 20 else 0).filter(ImageFilter.MaxFilter(11))
    halo = Image.composite(Image.new("L", (w, h), 255), m, dm).filter(ImageFilter.GaussianBlur(1.0))
    white = Image.new("L", (w, h), 255)
    img.alpha_composite(Image.merge("RGBA", (white, white, white, halo)))
    img.alpha_composite(dev)
    # 3) new badges
    a = Art(w, h)
    kb = variant == "kbm"
    if lab["L2"] is not None:
        for name, (cx, cy) in SHOULDER.items():
            if kb: a.key(cx, cy, lab[name], w=19, h=18, fs=12)
            else: a.badge(cx, cy, lab[name], minw=40)
        for cx in (343, 377):
            if kb: a.key(cx + 3, 339, lab["L3"], w=18, h=18, fs=12)
            else: a.badge(cx, 339, lab["L3"], fs=11, h=27, minw=27)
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
    if kb:
        for cy in (244, 275):
            a.key(358, cy, "A"); a.key(379, cy, "D")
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


def mail_overlay(variant, src):
    return select_badge(variant, *src.size, 72, 57, 56, 22, r=4, line=2.2)


def overlays(src_dir, outs):
    n = 0
    for tex, fn in ((CTRL_TEX, controls_overlay), (SKIP_TEX, skip_overlay),
                    (RESET_TEX, reset_overlay), (MAIL_TEX, mail_overlay)):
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
