"""Builds the HD texture pack used by the pocrender ddraw.dll.

    python hdpack.py prepare  <game>     decode assets, write upscaler input + manifest
    python hdpack.py upscale  <game>     run waifu2x (CUnet, 4x) on what is missing
    python hdpack.py finalize <game>     write hd/<game>/... RGBA PNGs and index.tsv
    python hdpack.py all      <game>

Every picture the engine may blit is identified at runtime by `content_key`
(a hash of its 32-bit pixels with the alpha byte ignored). The index maps each
key to an HD file plus a rotation, because the engine rotates the 50x72
minis (opponent side, defence position). Minis reuse the HD version of the
full 200x290 card, which carries far more detail than an upscaled mini.

The alpha channel of an HD file is the upscaled colour-key mask (BMPs: key =
pixel (0,0), as in the engine) or the YGA alpha.
"""
import json
import os
import subprocess
import sys

import numpy as np
from PIL import Image

import pocarc

HERE = os.path.dirname(os.path.abspath(__file__))
# waifu2x-ncnn-vulkan (https://github.com/nihui/waifu2x-ncnn-vulkan): set WAIFU2X to its exe
WAIFU2X = os.environ.get("WAIFU2X", r"D:\tools_dl\waifu2x\waifu2x-ncnn-vulkan-20250915-windows\waifu2x-ncnn-vulkan.exe")
SCALE = 4
FORCE = "--force" in sys.argv

M64 = (1 << 64) - 1


def splitmix64(z):
    """Vectorised splitmix64 over a uint64 array (wrap-around arithmetic)."""
    z = z + np.uint64(0x9E3779B97F4A7C15)
    z = (z ^ (z >> np.uint64(30))) * np.uint64(0xBF58476D1CE4E5B9)
    z = (z ^ (z >> np.uint64(27))) * np.uint64(0x94D049BB133111EB)
    return z ^ (z >> np.uint64(31))


def content_key(bgr):
    """Same hash as pocrender's ContentKey(): sum((rgb+1) * splitmix64(i)) ^ splitmix64(w<<16|h)."""
    h, w = bgr.shape[:2]
    b = bgr.astype(np.uint64)
    rgb = (b[:, :, 0] | (b[:, :, 1] << np.uint64(8)) | (b[:, :, 2] << np.uint64(16))).ravel() + np.uint64(1)
    with np.errstate(over="ignore"):
        k = splitmix64(np.arange(rgb.size, dtype=np.uint64))
        s = int(np.sum(rgb * k, dtype=np.uint64))
        s ^= int(splitmix64(np.array([(w << 16) | h], dtype=np.uint64))[0])
    return s & M64


def decode(path):
    """Returns (bgr uint8 HxWx3, alpha uint8 HxW or None) as the engine sees it."""
    low = path.lower()
    if low.endswith(".bmp"):
        bgr = np.array(Image.open(path).convert("RGB"))[:, :, ::-1].copy()
        key = bgr[0, 0]
        alpha = np.where((bgr == key).all(2), 0, 255).astype(np.uint8)
        return bgr, alpha
    if low.endswith(".yga"):
        w, h, px = pocarc.yga_decode(open(path, "rb").read())
        a = np.frombuffer(px, np.uint8).reshape(h, w, 4)
        return a[:, :, :3].copy(), a[:, :, 3].copy()
    return None, None


SIG_W, SIG_H = 20, 29


def signature(bgr):
    """Mean colour of a SIG_W x SIG_H grid of cells (cell i spans pixels
    i*w//SIG_W .. (i+1)*w//SIG_W). Same as pocrender's Signature()."""
    h, w = bgr.shape[:2]
    out = np.zeros((SIG_H, SIG_W, 3), np.uint8)
    a = bgr.astype(np.float64)
    for j in range(SIG_H):
        y0, y1 = j * h // SIG_H, (j + 1) * h // SIG_H
        for i in range(SIG_W):
            x0, x1 = i * w // SIG_W, (i + 1) * w // SIG_W
            out[j, i] = np.floor(a[y0:y1, x0:x1].reshape(-1, 3).mean(0) + 0.5)
    return out


def write_signatures(game, manifest):
    """cardsig.bin: u32 count, then per entry u8 rot, 3 pad, char[124] hd path,
    SIG_H*SIG_W*3 bytes. Used to recognise the engine's rescaled card copies
    (hand cards etc.), which no exact key can match."""
    import struct
    src = os.path.join(HERE, "assets", "extracted", game)
    recs = []
    for e in manifest:
        if not e["rel"].startswith("card/") or not os.path.exists(pack_dir(game, e["hd"])):
            continue
        bgr, _ = decode(os.path.join(src, e["rel"]))
        for rot in (0, 1, 2, 3):
            sig = signature(np.ascontiguousarray(np.rot90(bgr, rot)))
            recs.append(struct.pack("<B3x124s", rot, e["hd"].encode()) + sig.tobytes())
    with open(pack_dir(game, "cardsig.bin"), "wb") as f:
        f.write(struct.pack("<I", len(recs)) + b"".join(recs))
    print("signatures:", len(recs))


def write_cursor_masks(game):
    """cursormask.bin: which pixels of each cursor sprite belong to the hand.

    With the Windows cursor enabled, pocrender clears these pixels in the
    engine's cursor pictures, so the plain hand disappears and the action
    cursors keep only their label ("Angreifen!" etc.). Format: u32 count,
    then per sprite u64 content key, u16 w, u16 h, w*h bits (1 = hand)."""
    import struct
    src = os.path.join(HERE, "assets", "extracted", game, "cursor")
    hands = []
    for n in ("cursor00.yga", "cursor01.yga"):
        bgr, a = decode(os.path.join(src, n))
        hands.append((bgr.astype(int), a))
    recs = []
    for f in sorted(os.listdir(src)):
        if not f.endswith(".yga"):
            continue
        bgr, a = decode(os.path.join(src, f))
        h, w = a.shape
        mask = np.zeros((h, w), bool)
        if f in ("cursor00.yga", "cursor01.yga"):
            mask[:] = True
        else:
            best = (0.0, None)
            for hb, ha in hands:
                th, tw = ha.shape
                opaque = ha > 0
                for dy in range(0, h - th + 1):
                    for dx in range(0, w - tw + 1):
                        same = (bgr[dy:dy + th, dx:dx + tw].astype(int) == hb).all(2) & (a[dy:dy + th, dx:dx + tw] == ha)
                        score = (same & opaque).sum() / max(1, opaque.sum())
                        if score > best[0]:
                            best = (score, (dx, dy, same & opaque))
            if best[0] >= 0.6:
                dx, dy, _ = best[1]
                # Within the hand's footprint, also take pixels that are only
                # close to the template (its soft shadow is composited a little
                # differently in every sprite); the labels differ strongly.
                for hb, ha in hands:
                    th, tw = ha.shape
                    sub = bgr[dy:dy + th, dx:dx + tw].astype(int)
                    sa = a[dy:dy + th, dx:dx + tw].astype(int)
                    close = (np.abs(sub - hb).max(2) <= 48) & (np.abs(sa - ha.astype(int)) <= 96) & (ha > 0)
                    mask[dy:dy + th, dx:dx + tw] |= close
        if mask.any():
            bits = np.packbits(mask.ravel(), bitorder="little").tobytes()
            recs.append(struct.pack("<QHH", content_key(bgr), w, h) + bits)
            print("cursor", f, "hand pixels", int(mask.sum()))
    with open(pack_dir(game, "cursormask.bin"), "wb") as fo:
        fo.write(struct.pack("<I", len(recs)) + b"".join(recs))


def work_dir(game, *p):
    return os.path.join(HERE, "work", game, *p)


def pack_dir(game, *p):
    return os.path.join(HERE, "hd", game, *p)


def prepare(game):
    src = os.path.join(HERE, "assets", "extracted", game)
    os.makedirs(work_dir(game, "in"), exist_ok=True)
    cards = {}
    items = []
    for root, _, files in os.walk(src):
        for f in sorted(files):
            p = os.path.join(root, f)
            rel = os.path.relpath(p, src).replace("\\", "/")
            if not rel.lower().endswith((".bmp", ".yga")):
                continue
            items.append(rel)
            if rel.startswith("card/"):
                cards[os.path.basename(rel).lower()] = rel
    manifest = []
    for n, rel in enumerate(items):
        try:
            bgr, alpha = decode(os.path.join(src, rel))
        except Exception as e:  # a few odd files; they simply stay low-res
            print("skip", rel, e)
            continue
        is_mini = rel.startswith("mini/")
        rots = (0, 1, 2, 3) if rel.startswith(("card/", "mini/")) else (0,)
        keys = []
        for r in rots:
            keys.append(["%016x" % content_key(np.ascontiguousarray(np.rot90(bgr, r))), r])
        hd = rel.rsplit(".", 1)[0] + ".png"
        upscale = True
        if is_mini and os.path.basename(rel).lower() in cards:
            hd = cards[os.path.basename(rel).lower()].rsplit(".", 1)[0] + ".png"
            upscale = False
        entry = {"rel": rel, "w": bgr.shape[1], "h": bgr.shape[0], "keys": keys, "hd": hd, "id": "%05d" % n}
        if upscale:
            inp = work_dir(game, "in", entry["id"] + ".png")
            if not os.path.exists(inp):
                Image.fromarray(bgr[:, :, ::-1]).save(inp)
            np.save(work_dir(game, "in", entry["id"] + "_a.npy"), alpha)
        entry["upscale"] = upscale
        manifest.append(entry)
        if n % 250 == 0:
            print("prepare", n, "/", len(items))
    json.dump(manifest, open(work_dir(game, "manifest.json"), "w"), indent=0)
    print("prepared", len(manifest), "pictures,", sum(e["upscale"] for e in manifest), "to upscale")


def upscale(game):
    inp, out = work_dir(game, "in"), work_dir(game, "out")
    os.makedirs(out, exist_ok=True)
    todo = work_dir(game, "todo")
    os.makedirs(todo, exist_ok=True)
    # waifu2x works on whole directories; hand it only the missing files.
    for f in os.listdir(todo):
        os.remove(os.path.join(todo, f))
    n = 0
    for f in os.listdir(inp):
        if f.endswith(".png") and not os.path.exists(os.path.join(out, f)):
            os.link(os.path.join(inp, f), os.path.join(todo, f))
            n += 1
    print("upscaling", n, "pictures")
    if n:
        subprocess.run([WAIFU2X, "-i", todo, "-o", out, "-n", "1", "-s", str(SCALE),
                        "-m", os.path.join(os.path.dirname(WAIFU2X), "models-cunet"), "-j", "2:2:2"], check=True)


def finalize(game):
    manifest = json.load(open(work_dir(game, "manifest.json")))
    rows = []
    for n, e in enumerate(manifest):
        dst = pack_dir(game, e["hd"])
        if e["upscale"]:
            up = work_dir(game, "out", e["id"] + ".png")
            if not os.path.exists(up):
                continue
            if FORCE or not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(up):
                rgb = Image.open(up).convert("RGB")
                alpha = np.load(work_dir(game, "in", e["id"] + "_a.npy"))
                a = np.array(Image.fromarray(alpha).resize(rgb.size, Image.Resampling.LANCZOS))
                # Colours stay as upscaled: the key colour mixed into edges is
                # removed by pocrender only where a picture is drawn keyed (the
                # key colour can also be part of the picture, e.g. white text).
                px = np.array(rgb)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                Image.fromarray(np.dstack([px, a])).save(dst, compress_level=1)
        elif not os.path.exists(pack_dir(game, e["hd"])) and not any(
                m["hd"] == e["hd"] and m["upscale"] for m in manifest):
            continue
        for key, rot in e["keys"]:
            rows.append(f"{key}\t{e['w']}\t{e['h']}\t{rot}\t{e['hd']}\t{e['rel']}")
        if n % 250 == 0:
            print("finalize", n, "/", len(manifest))
    os.makedirs(pack_dir(game), exist_ok=True)
    with open(pack_dir(game, "index.tsv"), "w", encoding="utf-8") as f:
        f.write("# key\tw\th\trot\thd\tsource\n")
        f.write("\n".join(rows) + "\n")
    print("index:", len(rows), "keys")
    write_signatures(game, manifest)
    write_cursor_masks(game)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    cmd, game = sys.argv[1], sys.argv[2]
    for step in ((prepare, upscale, finalize) if cmd == "all" else (globals()[cmd],)):
        step(game)
