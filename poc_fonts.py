"""Redraws every font picture of the games for the HD pack (counters, ATK/DEF on
the field, damage and life points, chain numbers, deck editor numbers, the
"DEMO" lettering): the upscaler turned these pixel fonts into jagged blobs.

For each picture one consistent typeface is used:
  * measured from the original: digit height and baseline, slant (italic),
    outline width, outline colour and fill colour (with its vertical gradient);
  * the font: the installed typeface whose glyphs match the original shapes
    best (compared for all glyphs of the picture), drawn with those measures
    and a common horizontal scale;
  * every glyph is placed on the original glyph's position (ink centre,
    common baseline), on a fully transparent background.
pocrender treats these pictures like text: the old glyph pixels are taken out
of the frame and only the new lettering is drawn (gpu.cpp, glyph layers).

    python poc_fonts.py            write hd/<game>/.../*.png (all games)
    python poc_fonts.py preview    only write a preview sheet to work/fonts.png

Originals of the replaced HD files are kept in backup/hd_fonts_orig/<game>/.
"""
import os
import shutil
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy import ndimage

HERE = os.path.dirname(os.path.abspath(__file__))
GAMES = ("yugi", "kaiba", "joey")
OUT = 4                      # pack scale
K = 16                       # drawing units per original pixel
FD = "C:/Windows/Fonts/"
FBIG = 200                   # size the glyphs are rendered at before scaling

SANS = [("impact.ttf", None), ("ARIALNB.TTF", None), ("arialbd.ttf", None), ("ariblk.ttf", None),
        ("ARLRDBD.TTF", None), ("tahomabd.ttf", None), ("verdanab.ttf", None), ("FRADM.TTF", None),
        ("FRADMCN.TTF", None), ("FRAHV.TTF", None), ("BRLNSDB.TTF", None), ("AGENCYB.TTF", None),
        ("GOTHICB.TTF", None), ("BERNHC.TTF", None), ("ERASBD.TTF", None), ("GILSANUB.TTF", None),
        ("TCB_____.TTF", None), ("trebucbd.ttf", None), ("segoeuib.ttf", None), ("calibrib.ttf", None),
        ("COOPBL.TTF", None), ("micross.ttf", None),
        ("bahnschrift.ttf", "Bold"), ("bahnschrift.ttf", "Bold Condensed"), ("bahnschrift.ttf", "Bold SemiCondensed"),
        ("bahnschrift.ttf", "SemiBold Condensed"), ("bahnschrift.ttf", "Regular")]
SERIF = [("timesbd.ttf", None), ("times.ttf", None), ("pala.ttf", None), ("palab.ttf", None), ("BKANT.TTF", None),
         ("BOOKOS.TTF", None), ("BOOKOSB.TTF", None), ("CENTURY.TTF", None), ("SCHLBKB.TTF", None),
         ("GOUDOS.TTF", None), ("GOUDOSB.TTF", None), ("BASKVILL.TTF", None), ("BOD_R.TTF", None),
         ("BOD_B.TTF", None), ("ROCK.TTF", None), ("ROCKB.TTF", None), ("cambriab.ttf", None), ("sylfaen.ttf", None)]
DIGITS = list("0123456789")
UP15 = [str(i) for i in range(1, 16)]
GRAD = {"grad": True}
# The damage and chain digits are upright with slanted cuts, the DEMO
# lettering leans a little: drawn with a light italic to keep their look.
DYN = {"grad": True, "slant": 0.13}
LEAN = {"slant": 0.13}
WORD = [("bahnschrift.ttf", "Bold")]   # the same in every language (best match for "DEMO")
# Picture (path below the game prefix) -> (glyphs in equal cells, candidate
# fonts[, options]). One string filling the whole picture is a word.
# Options: grad = keep the fill's vertical gradient (else one fill colour),
# slant = lean, halo = a plate of one colour around (and inside) the glyphs.
FONTS = {
    "duel/font/duel_fonts.bmp": (DIGITS + ["/"], SANS),
    "duel/font/duel_fontl.bmp": (DIGITS, SANS),
    "duel/font/duel_fontm.bmp": (DIGITS + ["/"], SANS),
    "duel/font/duel_fontm_k.bmp": (DIGITS + ["/"], SANS),
    "duel/font/duel_fontm_b.bmp": (DIGITS, SANS, GRAD),
    "duel/font/duel_fontm_r.bmp": (DIGITS, SANS, GRAD),
    "duel/font/duel_fontm_y.bmp": (DIGITS, SANS, GRAD),
    "duel/font/damage00.bmp": (DIGITS + ["+", "-"], SANS, DYN),
    "duel/font/damage01.bmp": (DIGITS + ["+", "-"], SANS, DYN),
    "duel/life/lp_123.bmp": (DIGITS, SANS),
    "duel/chain/chain_font.bmp": (DIGITS, SANS, DYN),
    "deck_c/font/font_small.bmp": (DIGITS, SANS),
    "deck_c/font/font_k_kousyu.bmp": (DIGITS, SANS),
    "deck_c/font/font_k_sura.bmp": (["/"], SANS),
    "deck_c/font/font_big.bmp": (DIGITS + [""], SERIF),
    "deck_c/font/font_big_red.bmp": (DIGITS + [""], SERIF),
    "deck_c/font/font_k_star.bmp": ([str(i) for i in range(1, 13)], SERIF),
    "deck_c/font/font_maisuu.bmp": (UP15, SERIF),
    "deck_c/font/font_maisuu_s.bmp": (UP15, SERIF),
    "deck_c/card_koukan/font_maisuu.bmp": (UP15, SERIF),
    "deck_c/card_koukan/font_maisuu_s.bmp": (UP15, SERIF),
    "list/get_font.bmp": (DIGITS, SERIF),
    "list/page_font.bmp": (DIGITS, SERIF, {"halo": True}),
    "duel/effect/demo_font_e.bmp": (["DEMONSTRATION"], WORD, LEAN),
    "duel/effect/demo_font_f.bmp": (["DÉMONSTRATION"], WORD, LEAN),
    "duel/effect/demo_font_g.bmp": (["DEMO"], WORD, LEAN),
    "duel/effect/demo_font_i.bmp": (["DIMOSTRAZIONE"], WORD, LEAN),
    "duel/effect/demo_font_s.bmp": (["DEMOSTRACIÓN"], WORD, LEAN),
}
_fonts = {}


def font(spec):
    if spec not in _fonts:
        f = ImageFont.truetype(FD + spec[0], FBIG)
        if spec[1]:
            f.set_variation_by_name(spec[1])
        _fonts[spec] = f
    return _fonts[spec]


_big = {}


def big_glyph(text, spec):
    """Fill mask of `text` at FBIG, the baseline row, and the ink box."""
    k = (text, spec)
    if k not in _big:
        f = font(spec)
        w = int(f.getlength(text)) + FBIG
        im = Image.new("L", (w, FBIG * 2), 0)
        ImageDraw.Draw(im).text((FBIG // 2, int(FBIG * 1.4)), text, font=f, fill=255, anchor="ls")
        _big[k] = (im, int(FBIG * 1.4), im.getbbox())
    return _big[k]


# ------------------------------------------------------------ measuring
class Glyph:
    def __init__(self, ch, box, ink, px):
        self.ch, self.box, self.ink, self.px = ch, box, ink, px   # box: x0, y0, x1, y1 (picture pixels)

    @property
    def digit(self):
        return self.ch.isdigit()


def glyphs_of(src, chars):
    key = src[0, 0]
    ink_all = ~(src == key).all(2)
    H, W, _ = src.shape
    cw = W // len(chars)
    out = []
    for i, ch in enumerate(chars):
        if not ch:
            continue
        cx0, cx1 = i * cw, (W if i == len(chars) - 1 else (i + 1) * cw)
        ys, xs = np.nonzero(ink_all[:, cx0:cx1])
        if not len(xs):
            continue
        x0, x1, y0, y1 = xs.min() + cx0, xs.max() + 1 + cx0, ys.min(), ys.max() + 1
        g = Glyph(ch, (x0, y0, x1, y1), ink_all[y0:y1, x0:x1], src[y0:y1, x0:x1])
        g.cell = (cx0, cx1)
        out.append(g)
    return out, key


def slant_of(gs, word=False):
    """Lean of the glyphs (horizontal shift per pixel upwards, italic > 0):
    slope of their left and right edges in the middle rows."""
    vals = []
    for g in gs:
        if g.ch in "/+-":
            continue
        ink = g.ink
        h = ink.shape[0]
        if h < 6:
            continue
        rows = range(int(h * 0.2), int(np.ceil(h * 0.8)))
        if word:
            # each letter: runs of ink columns
            cols = ink.any(0)
            idx = np.nonzero(np.diff(np.r_[0, cols.astype(int), 0]))[0].reshape(-1, 2)
            parts = [ink[:, a:b] for a, b in idx if b - a >= 2]
        else:
            parts = [ink]
        for p in parts:
            L, R, Y = [], [], []
            for r in rows:
                xs = np.nonzero(p[r])[0]
                if len(xs):
                    L.append(xs[0]); R.append(xs[-1]); Y.append(r)
            if len(Y) >= 3:
                vals.append(-np.polyfit(Y, L, 1)[0])
                vals.append(-np.polyfit(Y, R, 1)[0])
    if not vals:
        return 0.0
    s = float(np.median(vals))
    return s if s >= 0.08 else 0.0     # serifs make upright fonts look slightly backwards


def colours_of(gs, key, grad):
    """Outline colour (or None), outline width (pixels) and a function giving
    the fill colour at a relative height 0 (top) .. 1 (bottom)."""
    ring, inner, all_px = [], [], []
    for g in gs:
        # ring: the outermost pixels; inner: the core of the strokes
        dist = ndimage.distance_transform_edt(np.pad(g.ink, 1))[1:-1, 1:-1]
        ring.append(g.px[g.ink & (dist <= 1)])
        core = dist >= max(2, 0.6 * dist.max())
        inner.append(g.px[core])
        all_px.append(g.px[g.ink])
    ring, inner = np.concatenate(ring), np.concatenate([i for i in inner if len(i)] or [np.zeros((0, 3))])
    outline = None
    if len(inner):
        rc, ic = np.median(ring, 0), np.median(inner, 0)
        if np.abs(rc - ic).sum() > 90:
            outline = rc
    t = 0.0
    if outline is not None:
        # outline width: erosion rings that are mostly outline coloured
        fill_c = np.median(inner, 0)
        ws = []
        for g in gs:
            m, k = g.ink.copy(), 0
            while m.any() and k < 4:
                er = ndimage.binary_erosion(m)
                ring = m & ~er
                o = (np.abs(g.px[ring] - outline).sum(1) < np.abs(g.px[ring] - fill_c).sum(1)).mean()
                if o < 0.5:
                    break
                k += 1
                m = er
            ws.append(k)
        t = float(max(1, np.median(ws))) if ws else 1.0
    # fill: the pixels inside the outline (or least mixed with the key)
    prof = np.zeros((32, 3))
    cnt = np.zeros(32)
    flat = []
    for g in gs:
        if outline is not None:
            sel = g.ink & (np.abs(g.px - outline).sum(2) >= np.abs(g.px - np.median(inner, 0)).sum(2))
        else:
            d = np.abs(g.px - key).sum(2)
            sel = g.ink & (d >= np.median(d[g.ink]))
        ys, xs = np.nonzero(sel)
        h = g.ink.shape[0]
        for y, x in zip(ys, xs):
            b = min(31, int((y + 0.5) / h * 32))
            prof[b] += g.px[y, x]
            cnt[b] += 1
        flat.append(g.px[sel])
    flat = np.concatenate(flat)
    one = np.median(flat, 0) if outline is not None else flat.mean(0)
    if grad and cnt.sum():
        known = np.nonzero(cnt)[0]
        prof = np.array([prof[i] / cnt[i] if cnt[i] else prof[known[np.abs(known - i).argmin()]] / cnt[known[np.abs(known - i).argmin()]]
                         for i in range(32)])
        prof = ndimage.uniform_filter1d(prof, 3, axis=0)
        fill = lambda r: prof[np.clip((r * 32).astype(int), 0, 31)]
    else:
        fill = lambda r: np.tile(one, (len(r), 1))
    return outline, t, fill


# ------------------------------------------------------------ drawing
def layout(gs, spec, t, slant, word):
    """Common scale (vertical f, horizontal f*sx), baseline and glyph height in
    picture pixels for the glyphs drawn with `spec`."""
    ref = [g for g in gs if (g.digit or word)] or gs
    top = np.median([g.box[1] for g in ref])
    bottom = np.median([g.box[3] for g in ref])
    if word:
        im, base, bb = big_glyph(gs[0].ch, spec)
        ref_h = bb[3] - bb[1]
        bottom = gs[0].box[3]
        top = gs[0].box[1]
        desc = bb[3] - base
    else:
        _, base, bb = big_glyph("0", spec)
        ref_h = bb[3] - bb[1]
        desc = bb[3] - base
    inner_h = max(1.0, (bottom - top) - 2 * t)
    f = inner_h * K / ref_h                         # drawing units per big pixel, vertically
    baseline = (bottom - t) * K - desc * f          # drawing units
    ratios = []
    for g in gs:
        if g.ch in "1/+-" or len(g.ch) > 1 and not word:
            continue
        _, _, gb = big_glyph(g.ch, spec)
        # the glyph itself (without slant and outline) has to fill the rest
        # (the slant is left out: the originals keep their width when leaning)
        room = (g.box[2] - g.box[0]) * K - 2 * t * K
        ratios.append(room / ((gb[2] - gb[0]) * f))
    sx = float(np.clip(np.median(ratios), 0.45, 2.2)) if ratios else 1.0
    return f, sx, baseline


def render(gs, W, H, spec, t, slant, word):
    """Fill and fill+outline coverage (drawing units) of all glyphs."""
    f, sx, baseline = layout(gs, spec, t, slant, word)
    fill = np.zeros((H * K, W * K), np.float32)
    allc = np.zeros_like(fill)
    for g in gs:
        im, base, bb = big_glyph(g.ch, spec)
        cxb = (bb[0] + bb[2]) / 2
        cyb = (bb[1] + bb[3]) / 2
        # ink centre of the original glyph; the new one's centre (after the
        # slant about the baseline) goes there
        ox = (g.box[0] + g.box[2]) / 2 * K
        ymid = baseline + (cyb - base) * f
        xoff = ox - slant * (baseline - ymid)
        # never wider than the original glyph allows (tighter two-digit cells)
        room = (g.box[2] - g.box[0] + 2) * K - abs(slant) * (bb[3] - bb[1]) * f - 2 * t * K
        gsx = min(sx, room / ((bb[2] - bb[0]) * f)) if g.ch not in "1/" else sx
        a = 1 / (f * gsx)
        coef = (a, slant * a, cxb - (xoff + slant * baseline) * a, 0, 1 / f, base - baseline / f)
        c0, c1 = g.cell
        cw = (c1 - c0) * K
        part = im.transform((W * K, H * K), Image.AFFINE, coef, Image.BICUBIC)
        m = np.asarray(part, np.float32) / 255
        cellmask = np.zeros_like(m)
        cellmask[:, c0 * K:c0 * K + cw] = 1
        m *= cellmask
        if t > 0:
            dist = ndimage.distance_transform_edt(m < 0.5)
            o = np.clip(t * K + 0.5 - dist, 0, 1) * cellmask
        else:
            o = m
        fill = np.maximum(fill, m)
        allc = np.maximum(allc, np.maximum(m, o))
    return fill, allc


def score(gs, W, H, fillall):
    """Similarity of the drawn glyphs to the original ink (soft IoU at 1x)."""
    _, allc = fillall
    cov = allc.reshape(H, K, W, K).mean((1, 3))
    s = []
    for g in gs:
        x0, y0, x1, y1 = g.box
        c0, c1 = g.cell
        orig = np.zeros((H, c1 - c0))
        orig[y0:y1, x0 - c0:x1 - c0] = g.ink
        new = cov[:, c0:c1]
        s.append(np.minimum(orig, new).sum() / max(1e-6, np.maximum(orig, new).sum()))
    return float(np.mean(s))


def redraw(path, chars, cands, opts=None):
    """New HD picture for the font picture at `path` (RGBA, colours mixed with
    the key colour at the edges like the upscaled pack pictures), and the
    chosen font."""
    opts = opts or {}
    src = np.asarray(Image.open(path).convert("RGB")).astype(np.float32)
    H, W, _ = src.shape
    halo = None
    if opts.get("halo"):
        # the plate: the colour of the outermost pixels, also inside the
        # glyphs' holes; the glyphs proper are measured without it
        key0 = src[0, 0]
        ink0 = ~(src == key0).all(2)
        dist = ndimage.distance_transform_edt(np.pad(ink0, 1))[1:-1, 1:-1]
        halo = np.median(src[ink0 & (dist <= 1)], 0)
        near = (np.abs(src - halo).sum(2) < 40) & ink0
        src = src.copy()
        src[near] = key0
        hw = 2 if (np.abs(src[ink0 & (dist > 1) & (dist <= 2)] - halo).sum(1) < 40).mean() > 0.5 else 1
    gs, key = glyphs_of(src, chars)
    word = len(gs) == 1 and len(gs[0].ch) > 2
    slant = opts.get("slant", slant_of(gs, word))
    outline, t, fillfn = colours_of(gs, key, opts.get("grad", False))
    best = None
    for spec in cands:
        r = render(gs, W, H, spec, t, slant, word)
        s = score(gs, W, H, r)
        if not best or s > best[0]:
            best = (s, spec, r)
    s, spec, (fill, allc) = best
    # colours: fill by height within the glyph rows, outline around
    ref = [g for g in gs if g.digit or word] or gs
    top = np.median([g.box[1] for g in ref]) * K
    bottom = np.median([g.box[3] for g in ref]) * K
    rel = np.clip((np.arange(H * K) + 0.5 - top) / max(1, bottom - top), 0, 1)
    fc = fillfn(rel)[:, None, :]
    if outline is not None:
        col = outline * (1 - fill[..., None]) + fc * fill[..., None]
    else:
        col = np.broadcast_to(fc, (H * K, W * K, 3))
    if halo is not None:
        plate = np.zeros_like(allc)
        for g in gs:
            c0, c1 = g.cell[0] * K, g.cell[1] * K
            m = ndimage.binary_fill_holes(allc[:, c0:c1] > 0.5)
            d = ndimage.distance_transform_edt(~m)
            plate[:, c0:c1] = np.clip(hw * K + 0.5 - d, 0, 1)
        col = halo * (1 - allc[..., None]) + col * allc[..., None]
        allc = np.maximum(allc, plate)
    # premultiplied, area average down to the pack scale (numpy: PIL would
    # premultiply RGBA once more)
    pre = np.dstack([col * allc[..., None], allc * 255])
    n = K // OUT
    small = pre.reshape(H * OUT, n, W * OUT, n, 4).mean((1, 3))
    a = small[..., 3:4] / 255
    rgb = small[..., :3] + key * (1 - a)
    im = Image.fromarray(np.dstack([rgb, small[..., 3:4]]).clip(0, 255).astype(np.uint8), "RGBA")
    return im, "%s%s slant %.2f outline %.2g match %.2f" % (spec[0], " " + spec[1] if spec[1] else "", slant, t, s)


def entries(game):
    """HD file -> (source picture, glyphs, fonts, options) of the font pictures in hd/<game>/index.tsv."""
    out = {}
    for line in open(os.path.join(HERE, "hd", game, "index.tsv"), encoding="utf-8"):
        if line.startswith("#"):
            continue
        c = line.rstrip("\n").split("\t")
        rel = c[5].split("/", 1)[1] if "/" in c[5] else c[5]
        if rel in FONTS:
            v = FONTS[rel]
            out[c[4]] = (c[5], v[0], v[1], v[2] if len(v) > 2 else {})
    return out


def show(im, scale=1):
    """The picture over a neutral background, edges un-mixed from the key."""
    a = np.asarray(im, np.float32)
    key = a[0, 0, :3]
    al = a[..., 3:4] / 255
    fg = np.where(al > 0, (a[..., :3] - key * (1 - al)) / np.maximum(al, 1e-3), 0)
    bg = np.full_like(fg, (70, 95, 75))
    out = Image.fromarray((fg * al + bg * (1 - al)).clip(0, 255).astype(np.uint8))
    return out.resize((out.width * scale, out.height * scale), Image.NEAREST) if scale > 1 else out


def main():
    preview = "preview" in sys.argv
    sheet = []
    done = {}
    for game in GAMES:
        bdir = os.path.join(HERE, "backup", "hd_fonts_orig", game)
        for hd, (srcrel, chars, cands, opts) in sorted(entries(game).items()):
            src = os.path.join(HERE, "assets", "extracted", game, *srcrel.split("/"))
            if not os.path.exists(src):
                continue
            if preview and game != "yugi":
                continue
            im, info = redraw(src, chars, cands, opts)
            print(game, hd, info)
            if preview:
                orig = Image.open(src).convert("RGB")
                sheet.append((orig.resize((orig.width * OUT, orig.height * OUT), Image.NEAREST), show(im)))
                continue
            dst = os.path.join(HERE, "hd", game, hd)
            bak = os.path.join(bdir, hd)
            if not os.path.exists(bak):
                os.makedirs(os.path.dirname(bak), exist_ok=True)
                shutil.copy2(dst, bak)
            im.save(dst)
    if preview:
        W = max(a.width + b.width for a, b in sheet) + 30
        H = sum(max(a.height, b.height) + 8 for a, b in sheet)
        out = Image.new("RGB", (W, H), (40, 40, 40))
        y = 0
        for old, new in sheet:
            out.paste(old, (0, y))
            out.paste(new, (old.width + 30, y))
            y += max(new.height, old.height) + 8
        os.makedirs(os.path.join(HERE, "work"), exist_ok=True)
        out.save(os.path.join(HERE, "work", "fonts.png"))


if __name__ == "__main__":
    main()
