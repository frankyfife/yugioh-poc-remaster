"""Redraws the games' cursor pictures for the HD pack: the pointing hand (from
assets/cursor_ref/hand.png) and the action labels on it ("Setze!!" thought bubble, "Aktivieren!" star,
"Angriffsposition" lettering ...) as vector art, with crisp lettering, in all
five languages. The three games share the same 61 cursor pictures.

    python poc_cursors.py            write hd/<game>/cursor/*.png (all games)
    python poc_cursors.py preview    only write a preview sheet to work/cursors.png

Each picture keeps the engine's size and hot spot (the fingertip, cursor_?.txt):
the new art is drawn in the original's 1x coordinates and rendered at the
pack's 4x scale. The labels take the place (bounding box) of the original
ones. The originals are kept in backup/hd_cursor_orig/<game>/.
cursor_pow (a shock wave) is left alone; the special summon seals keep their
upscaled picture with a new hand.
"""
import math
import os
import shutil
import sys

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

from hdpack import decode

HERE = os.path.dirname(os.path.abspath(__file__))
GAMES = ("yugi", "kaiba", "joey")
OUT = 4                 # pack scale
SS = 3                  # supersampling on top of that
K = OUT * SS            # drawing units per game pixel
FONT = "C:/Windows/Fonts/bahnschrift.ttf"

TEXT = {
    "g": dict(act="Aktivieren!", atk="Angreifen!", draw="Ziehen!!", flip="Flipp-\naktivieren!", fusion="Fusion!",
              rev="Zurückziehen!", set="Setze!!", setatk="Angriffs-\nposition", setdef="Verteidigungs-\nposition",
              summon="Aktivieren!", surrender="Aufgeben"),
    "e": dict(act="Activate!", atk="Attack!", draw="Draw!!", flip="Flip\nSummon!", fusion="Fusion!", rev="Reverse!",
              set="Set!!", setatk="Attack\nPosition", setdef="Defense\nPosition", summon="Summon!", surrender="Surrender"),
    "f": dict(act="Activer!!", atk="Attaque!", draw="Tirer!!", flip="Invocation\nRetournement!", fusion="Fusion!",
              rev="Inverse!", set="Engager!!", setatk="Position\nd'Attaque", setdef="Position\nde Défense",
              summon="Invoquer", surrender="Abandonner"),
    "i": dict(act="Attiva!", atk="Attacco!", draw="Pesca!!", flip="Evocazione\nimmediata!", fusion="Fusione!",
              rev="Inverti!", set="Disponi!!", setatk="Posizione\nd'attacco", setdef="Posizione\ndi difesa",
              summon="Evoca!", surrender="Abbandona"),
    "s": dict(act="¡Activar!", atk="¡Ataque!", draw="¡¡Robar!!", flip="¡Convocación\nde volteo!", fusion="¡Fusión!",
              rev="¡Invertir!", set="¡¡Colocar!!", setatk="Posición de\nataque", setdef="Posición de\ndefensa",
              summon="¡Convocar!", surrender="Rendirse"),
}
# Label style per action: kind, fill, text colour, text outline.
STYLE = {
    "act": ("star", (110, 240, 180), (240, 255, 150), (10, 80, 30)),
    "atk": ("star", (250, 214, 70), (255, 50, 160), (70, 10, 70)),
    "flip": ("star", (245, 85, 160), (140, 200, 255), (15, 30, 110)),
    "fusion": ("star", (95, 225, 240), (190, 255, 110), (10, 80, 30)),
    "rev": ("star", (245, 85, 160), (130, 240, 255), (15, 30, 110)),
    "draw": ("think", (255, 255, 255), (15, 15, 15), None),
    "set": ("think", (255, 255, 255), (15, 15, 15), None),
    "summon": ("think", (255, 255, 255), (15, 15, 15), None),
    "setatk": ("text", None, (190, 20, 35), (255, 255, 255)),
    "setdef": ("text", None, (140, 105, 255), (255, 255, 255)),
    "surrender": ("text", None, (255, 255, 255), (15, 15, 15)),
}
OUTLINE = (40, 22, 12, 255)


def src_dir(game="yugi"):
    return os.path.join(HERE, "assets", "extracted", game, "cursor")


# ------------------------------------------------------------ drawing helpers
class Canvas:
    """RGBA layer in drawing units (K per game pixel)."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.im = Image.new("RGBA", (w * K, h * K), (0, 0, 0, 0))

    def mask(self):
        return Image.new("L", self.im.size, 0)


def P(pts, ox=0.0, oy=0.0):
    return [((x + ox) * K, (y + oy) * K) for x, y in pts]


def ellipse_pts(cx, cy, rx, ry, rot=0.0, n=64):
    c, s = math.cos(rot), math.sin(rot)
    return [(cx + rx * math.cos(t) * c - ry * math.sin(t) * s, cy + rx * math.cos(t) * s + ry * math.sin(t) * c)
            for t in (2 * math.pi * i / n for i in range(n))]


def capsule_pts(x0, y0, x1, y1, r, n=24):
    a = math.atan2(y1 - y0, x1 - x0)
    pts = []
    for i in range(n + 1):
        t = a + math.pi / 2 + math.pi * i / n
        pts.append((x0 + r * math.cos(t), y0 + r * math.sin(t)))
    for i in range(n + 1):
        t = a - math.pi / 2 + math.pi * i / n
        pts.append((x1 + r * math.cos(t), y1 + r * math.sin(t)))
    return pts


def smooth_poly(pts, n=8):
    """Closed Catmull-Rom curve through pts."""
    out = []
    m = len(pts)
    for i in range(m):
        p0, p1, p2, p3 = pts[i - 1], pts[i], pts[(i + 1) % m], pts[(i + 2) % m]
        for j in range(n):
            t = j / n
            t2, t3 = t * t, t * t * t
            out.append(tuple(0.5 * (2 * p1[k] + (-p0[k] + p2[k]) * t + (2 * p0[k] - 5 * p1[k] + 4 * p2[k] - p3[k]) * t2 +
                                    (-p0[k] + 3 * p1[k] - 3 * p2[k] + p3[k]) * t3) for k in (0, 1)))
    return out


def shaded(size, mask, c0, c1, angle=0.0, box=None):
    """mask filled with a linear gradient c0 -> c1 along `angle` across box."""
    w, h = size
    x0, y0, x1, y1 = box or (0, 0, w, h)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    ca, sa = math.cos(angle), math.sin(angle)
    proj = (xx - x0) * ca + (yy - y0) * sa
    span = abs((x1 - x0) * ca) + abs((y1 - y0) * sa)
    t = np.clip(proj / max(span, 1), 0, 1)[..., None]
    c = np.array(c0, np.float32) * (1 - t) + np.array(c1, np.float32) * t
    rgba = np.dstack([c, np.asarray(mask, np.float32)[..., None]]).astype(np.uint8)
    return Image.fromarray(rgba, "RGBA")


def fill(layer, pts, colour, outline=None, width=0.0):
    d = ImageDraw.Draw(layer)
    if outline:
        d.polygon(pts, fill=outline)
        # inset by drawing the fill over a shrunken version: approximate with
        # a separate mask erosion
    d.polygon(pts, fill=colour)


def poly_mask(size, pts):
    m = Image.new("L", size, 0)
    ImageDraw.Draw(m).polygon(pts, fill=255)
    return m


def outline_of(mask, width):
    """Ring of `width` drawing units inside the edge of mask."""
    er = mask.filter(ImageFilter.MinFilter(int(width) * 2 + 1))
    return ImageChops.subtract(mask, er)


def grow(mask, width):
    return mask.filter(ImageFilter.MaxFilter(int(width) * 2 + 1))


def paint(dst, mask, colour):
    layer = Image.new("RGBA", dst.size, colour[:3] + (0,))
    layer.putalpha(mask)
    dst.alpha_composite(layer)


# ------------------------------------------------------------ the hand
# The hand is a picture (assets/cursor_ref/hand.png, cut out of the user's
# reference drawing hand_reference.jpg), scaled to the original's size with
# the fingertip on the engine's hot spot.
HAND_FILE = os.path.join(HERE, "assets", "cursor_ref", "hand.png")
HAND_H = 45.0            # game pixels from the fingertip to the cuff's bottom
TIP = {0: (8.5, 15.0), 1: (5.5, 12.0)}   # fingertip in the 64x64 frame (cursor00 / cursor01)
HAND = {}


def hand_picture(pose, tint):
    key = (pose, tint)
    if key not in HAND:
        im = Image.open(HAND_FILE).convert("RGBA")
        a = np.asarray(im.getchannel("A")) > 128
        ys, xs = np.nonzero(a)
        top = ys.min()
        tip = (xs[ys <= top + 3].mean(), float(top))
        sc = HAND_H * K / (ys.max() - top)
        im = im.resize((round(im.width * sc), round(im.height * sc)), Image.LANCZOS)
        tip = (tip[0] * sc, tip[1] * sc)
        if tint:
            # turn the skin cyan and the cuff blue (the "surrender" hand)
            hsv = np.asarray(im.convert("RGB").convert("HSV")).copy()
            hsv[..., 0] = (hsv[..., 0].astype(np.int32) + 121) % 256
            rgb = Image.fromarray(hsv, "HSV").convert("RGB")
            rgb.putalpha(im.getchannel("A"))
            im = rgb
        if pose:
            # pressed: tilted a little towards the fingertip
            pad = im.width // 2
            big = Image.new("RGBA", (im.width + 2 * pad, im.height + 2 * pad), (0, 0, 0, 0))
            big.paste(im, (pad, pad))
            tip = (tip[0] + pad, tip[1] + pad)
            im = big.rotate(8.0, Image.BICUBIC, expand=False, center=tip)
            im = im.crop(im.getbbox())
            a = np.asarray(im.getchannel("A")) > 128
            ys, xs = np.nonzero(a)
            tip = (xs[ys <= ys.min() + 3].mean(), float(ys.min()))
        HAND[key] = (im, tip)
    return HAND[key]


def draw_hand(cv, ox, oy, pose=0, tint=None):
    im, tip = hand_picture(pose, tint)
    tx, ty = TIP[pose]
    cv.im.alpha_composite(im, (round((tx + ox) * K - tip[0]), round((ty + oy) * K - tip[1])))


# ------------------------------------------------------------ labels
def fit_font(lines, box_w, box_h, start=40.0):
    size = start * K
    while size > 4 * K:
        f = ImageFont.truetype(FONT, int(size))
        f.set_variation_by_name("Bold Condensed")
        w = max(f.getbbox(l)[2] - f.getbbox(l)[0] for l in lines)
        lh = f.getbbox("ÄgÁ¡")[3] - f.getbbox("ÄgÁ¡")[1]
        h = lh * len(lines) * 0.92
        if w <= box_w and h <= box_h:
            return f, lh
        size *= 0.95
    return f, lh


def draw_text(cv, text, box, colour, stroke, stroke_w, inner=None):
    """Centred lines in box (game pixels); stroke_w in game pixels."""
    lines = text.split("\n")
    x0, y0, x1, y1 = box
    sw = int(stroke_w * K)
    f, lh = fit_font(lines, (x1 - x0) * K - 2 * sw, (y1 - y0) * K - 2 * sw)
    step = lh * 0.92
    total = step * (len(lines) - 1) + lh
    cy = (y0 + y1) / 2 * K - total / 2
    d = ImageDraw.Draw(cv.im)
    for i, l in enumerate(lines):
        bb = f.getbbox(l)
        x = (x0 + x1) / 2 * K - (bb[0] + bb[2]) / 2
        y = cy + i * step - f.getbbox("ÄgÁ¡")[1]
        if inner:   # a second, outer stroke (white lettering edge + dark rim)
            d.text((x, y), l, font=f, fill=inner, stroke_width=sw + int(0.9 * K), stroke_fill=inner)
        d.text((x, y), l, font=f, fill=colour + (255,), stroke_width=sw, stroke_fill=stroke + (255,) if stroke else None)


def star_pts(cx, cy, rx, ry, n=15, seed=1):
    rnd = np.random.RandomState(seed)
    pts = []
    for i in range(2 * n):
        t = math.pi * i / n + rnd.uniform(-0.08, 0.08)
        r = 1.0 if i % 2 == 0 else 0.70 + rnd.uniform(-0.04, 0.05)
        if i % 2 == 0:
            r *= rnd.uniform(0.86, 1.0)
        pts.append((cx + rx * r * math.cos(t), cy + ry * r * math.sin(t)))
    return pts


def draw_label(cv, kind, text, box, style, hand_tip):
    _, fillc, tc, oc = style
    x0, y0, x1, y1 = box
    size = cv.im.size
    ow = 1.0 * K
    if kind == "think":
        # main ellipse in the upper part, two puffs down towards the hand
        ey1 = y0 + (y1 - y0) * 0.70
        main = ellipse_pts((x0 + x1) / 2, (y0 + ey1) / 2, (x1 - x0) / 2 - 0.6, (ey1 - y0) / 2 - 0.6)
        # puffs on the way from the bubble's lower left towards the fingertip
        tx, ty = hand_tip
        bx, by = x0 + (x1 - x0) * 0.32, ey1 - 0.6
        ex, ey = tx + 4.5, ty + 1.0
        puffs = [ellipse_pts(bx + (ex - bx) * 0.30, by + (ey - by) * 0.30, 3.6, 2.0),
                 ellipse_pts(bx + (ex - bx) * 0.68, by + (ey - by) * 0.68, 2.4, 1.4)]
        for pts in [main] + puffs:
            m = poly_mask(size, P(pts))
            paint(cv.im, grow(m, ow * 0.6), (10, 10, 10))
            paint(cv.im, m, fillc)
        rx, ry = (x1 - x0) / 2, (ey1 - y0) / 2
        cx, cy = (x0 + x1) / 2, (y0 + ey1) / 2
        draw_text(cv, text, (cx - rx * 0.80, cy - ry * 0.70, cx + rx * 0.80, cy + ry * 0.66), tc, None, 0)
    elif kind == "star":
        cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
        rx, ry = (x1 - x0) / 2 - 0.4, (y1 - y0) / 2 - 0.4
        pts = star_pts(cx, cy, rx, ry, 15, seed=len(text))
        m = poly_mask(size, P(pts))
        paint(cv.im, grow(m, ow * 0.7), (10, 10, 10))
        paint(cv.im, m, fillc)
        inner = poly_mask(size, P(star_pts(cx, cy, rx * 0.84, ry * 0.80, 15, seed=len(text))))
        lighter = tuple(min(255, int(c + (255 - c) * 0.35)) for c in fillc)
        paint(cv.im, inner, lighter)
        draw_text(cv, text, (cx - rx * 0.76, cy - ry * 0.56, cx + rx * 0.76, cy + ry * 0.56), tc, oc, 0.75)
    else:
        draw_text(cv, text, (x0 + 0.5, y0 + 0.5, x1 - 0.5, y1 - 0.5), tc, (30, 30, 40), 0.55, inner=oc + (255,))


def draw_forbidden(cv, box):
    x0, y0, x1, y1 = box
    d = ImageDraw.Draw(cv.im)
    w = int(1.6 * K)
    d.rectangle([x0 * K + w / 2, y0 * K + w / 2, x1 * K - w / 2, y1 * K - w / 2], outline=(30, 0, 0, 255), width=w + int(0.8 * K))
    d.rectangle([x0 * K + w / 2, y0 * K + w / 2, x1 * K - w / 2, y1 * K - w / 2], outline=(235, 25, 25, 255), width=w)
    d.line([(x0 * K + w, y1 * K - w), (x1 * K - w, y0 * K + w)], fill=(30, 0, 0, 255), width=w + int(0.8 * K))
    d.line([(x0 * K + w, y1 * K - w), (x1 * K - w, y0 * K + w)], fill=(235, 25, 25, 255), width=w)


def add_shadow(im):
    a = im.getchannel("A")
    sh = Image.new("RGBA", im.size, (20, 20, 25, 0))
    off = Image.new("L", im.size, 0)
    off.paste(a, (int(2.6 * K), int(2.2 * K)))
    sh.putalpha(off.filter(ImageFilter.GaussianBlur(0.9 * K)).point(lambda v: v * 110 // 255))
    sh.alpha_composite(im)
    return sh


# ------------------------------------------------------------ one picture
FOOT = None


def hand_footprint():
    """cursor00's pixels (with shadow), for finding the original labels."""
    global FOOT
    if FOOT is None:
        _, a = decode(os.path.join(src_dir(), "cursor00.yga"))
        FOOT = np.asarray(Image.fromarray(a).filter(ImageFilter.MaxFilter(3))) > 0
    return FOOT


def label_box(a, ox, oy):
    m = a > 40
    fp = hand_footprint()
    h, w = a.shape
    sub = np.zeros_like(m)
    ys, xs = slice(max(0, oy), min(h, oy + 64)), slice(max(0, ox), min(w, ox + 64))
    sub[ys, xs] = fp[ys.start - oy:ys.stop - oy, xs.start - ox:xs.stop - ox]
    lab = m & ~sub
    if lab.sum() < 20:
        return None
    # drop the label's own grey shadow: keep pixels that are not plain grey
    ys, xs = np.nonzero(lab)
    return [xs.min(), ys.min(), xs.max() + 1, ys.max() + 1]


def render(name, orig_hd=None):
    """New 4x picture for cursor/<name> (an .yga name)."""
    bgr, a = decode(os.path.join(src_dir(), name))
    h, w = a.shape
    base = name[:-4]
    parts = base.split("_")
    cv = Canvas(w, h)
    big = w == 80
    ox, oy = 0, h - 64
    if base in ("cursor00", "cursor01"):
        draw_hand(cv, 0, 0, pose=1 if base == "cursor01" else 0)
    elif base.startswith("cursor_ssummon"):
        # keep the upscaled seal, without the old hand
        seal = orig_hd.convert("RGBA").resize((w * K, h * K), Image.LANCZOS)
        fp = Image.fromarray((hand_footprint() * 255).astype(np.uint8)).resize((64 * K, 64 * K), Image.BILINEAR)
        fp = grow(fp.point(lambda v: 255 if v > 60 else 0), 0.6 * K)
        hole = Image.new("L", seal.size, 0)
        hole.paste(fp, (ox * K, oy * K))
        seal.putalpha(ImageChops.subtract(seal.getchannel("A"), hole))
        cv.im.alpha_composite(seal)
        draw_hand(cv, ox, oy)
    elif base == "cursor_e_over":
        box = label_box(a, ox, oy)
        draw_forbidden(cv, box)
        draw_hand(cv, ox, oy)
    else:
        lang, act = parts[1], parts[2]
        style = STYLE[act]
        if act == "surrender":
            ox, oy = (53, 16) if big else (36, 1)
        box = label_box(a, ox, oy)
        tip = (9.6 + ox, 16 + oy)
        # bubbles and stars behind the hand, plain lettering in front of it
        if style[0] != "text":
            draw_label(cv, style[0], TEXT[lang][act], box, style, tip)
        draw_hand(cv, ox, oy, tint="blue" if act == "surrender" else None)
        if style[0] == "text":
            draw_label(cv, style[0], TEXT[lang][act], box, style, tip)
    im = add_shadow(cv.im)
    return im.resize((w * OUT, h * OUT), Image.LANCZOS)


def pack_entries(game):
    """cursor picture name -> HD file (relative to hd/<game>)."""
    out = {}
    for line in open(os.path.join(HERE, "hd", game, "index.tsv"), encoding="utf-8"):
        if line.startswith("#"):
            continue
        c = line.rstrip("\n").split("\t")
        if c[5].startswith("cursor/"):
            out[c[5][len("cursor/"):]] = c[4]
    return out


def main():
    preview = "preview" in sys.argv
    names = sorted(f for f in os.listdir(src_dir()) if f.endswith(".yga") and f != "cursor_pow.yga")
    entries = pack_entries("yugi")
    orig_dir = os.path.join(HERE, "backup", "hd_cursor_orig", "yugi")
    pics = {}
    for n in names:
        hd = entries.get(n)
        if not hd:
            continue
        op = os.path.join(orig_dir, os.path.basename(hd))
        orig = Image.open(op if os.path.exists(op) else os.path.join(HERE, "hd", "yugi", hd))
        pics[n] = render(n, orig)
        print(n)
    if preview:
        cell = 170
        sheet = Image.new("RGB", (8 * cell, ((len(pics) + 7) // 8) * (cell + 14)), (95, 110, 120))
        d = ImageDraw.Draw(sheet)
        for i, (n, im) in enumerate(sorted(pics.items())):
            t = im.copy()
            t.thumbnail((cell, cell), Image.LANCZOS)
            x, y = (i % 8) * cell, (i // 8) * (cell + 14)
            sheet.paste(t, (x, y + 14), t)
            d.text((x + 2, y), n[:-4], fill=(255, 255, 0))
        os.makedirs(os.path.join(HERE, "work"), exist_ok=True)
        sheet.save(os.path.join(HERE, "work", "cursors.png"))
        return
    for game in GAMES:
        ent = pack_entries(game)
        bdir = os.path.join(HERE, "backup", "hd_cursor_orig", game)
        os.makedirs(bdir, exist_ok=True)
        for n, im in pics.items():
            rel = ent.get(n)
            if not rel:
                continue
            dst = os.path.join(HERE, "hd", game, rel)
            bak = os.path.join(bdir, os.path.basename(rel))
            if not os.path.exists(bak) and os.path.exists(dst):
                shutil.copy2(dst, bak)
            im.save(dst)
        print(game, "done")


if __name__ == "__main__":
    main()
