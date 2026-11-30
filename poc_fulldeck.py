"""Yugi "Full Deck": all 771 cards of the series in Yugi the Destiny.

Yugi's card data (values, names, rules) already covers every card of the
series, but its data.dat lacks the pictures of Joey's cards and its picture
lists show the card back for them. This copies Joey's pictures, picture lists
and card texts into Yugi's data.dat; the HD renderer (`full_deck=1`) then
makes all cards Yugi's own (see src/pocrender/trunk.cpp, FullDeck).
The untouched original is kept as data.dat.orig and is the source of every
rebuild. Yugi prefers loose files in Version2/data over data.dat, so the
replaced files are also written there (originals in backup/yugi_data)."""
import os
import shutil
import struct

import pocarc
from poc_games import GAMES, HERE

CACHE = os.path.join(HERE, "fulldeck_cache")
LOOSE_BACKUP = os.path.join(HERE, "backup", "yugi_data")
MARKER = "card\\lon055.bmp"          # a Joey card picture (Earthbound Spirit)
LANGS = ("eng", "fra", "ger", "ita", "jpn", "spa")
# Taken from Joey as a whole: picture lists and the card texts (Yugi lacks a
# few names) with their indexes, plus the pack flags of all cards.
REPLACE = (["card\\list_card.txt", "mini\\list_card.txt", "bin#\\card_pack.bin"] +
           [f"bin#\\card_{kind}{lang}.bin" for kind in ("name", "desc", "indx", "sort") for lang in LANGS])
# Joey cards whose effect logic Yugi's program lacks (completely or partly,
# re/NOTES.md "Yugi Full Deck"): their pack flags are cleared, so Yugi never
# hands them out and its deck check leaves them out of decks. Card index
# (position in card_*.bin) -> name.
BLOCKED = {772: "Red-Moon Baby", 1072: "Spirit Elimination", 33: "The Dark Door",
           929: "Shield & Sword", 370: "Mystic Box", 483: "Drill Bug"}


def _block(path):
    """Clears the pack flags of BLOCKED in a card_pack.bin (u16 per card)."""
    with open(path, "rb") as f:
        flags = list(struct.unpack("<%dH" % (os.path.getsize(path) // 2), f.read()))
    if all(flags[i] == 0 for i in BLOCKED):
        return
    for i in BLOCKED:
        flags[i] = 0
    with open(path, "wb") as f:
        f.write(struct.pack("<%dH" % len(flags), *flags))


def paths():
    d = GAMES["yugi"]["dir"]
    return os.path.join(d, "data.dat"), os.path.join(d, "data.dat.orig"), os.path.join(GAMES["joey"]["dir"], "Data.dat")


def _loose(name):
    return os.path.join(GAMES["yugi"]["dir"], "data", *name.split("\\"))


def _swap_loose(files):
    """files: {archive name: new content path or None (= restore)}."""
    for name, src in files.items():
        dst, keep = _loose(name), os.path.join(LOOSE_BACKUP, *name.split("\\"))
        if not os.path.exists(dst) and not os.path.exists(keep):
            continue
        if src:
            if not os.path.exists(keep):
                os.makedirs(os.path.dirname(keep), exist_ok=True)
                shutil.copy2(dst, keep)
            shutil.copyfile(src, dst)
        elif os.path.exists(keep):
            shutil.copy2(keep, dst)


def available():
    return os.path.isfile(paths()[2])


def applied():
    cur = paths()[0]
    return os.path.isfile(cur) and any(e.name.lower() == MARKER for e in pocarc.read_index(cur))


def apply(enable, progress=None):
    """Build (enable) or restore (not enable) Yugi's data.dat."""
    cur, orig, joey = paths()
    if not enable:
        if os.path.exists(orig) and applied():
            shutil.copy2(orig, cur)
        _swap_loose({name: None for name in REPLACE})
        return
    pack = _loose("bin#\\card_pack.bin")
    if applied() and all(not os.path.exists(_loose(n)) or os.path.exists(os.path.join(LOOSE_BACKUP, *n.split("\\")))
                         for n in REPLACE):
        if os.path.exists(pack):
            _block(pack)   # Yugi reads the loose file before data.dat
        return
    if not available():
        raise FileNotFoundError("Joey the Passion (Data.dat) wurde nicht gefunden.")
    if not os.path.exists(orig):
        shutil.copy2(cur, orig)
    have = {e.name.lower() for e in pocarc.read_index(orig)}
    os.makedirs(CACHE, exist_ok=True)
    reps, adds = {}, {}
    with open(joey, "rb") as fh:
        for e in pocarc.read_index(joey):
            name = e.name.lower()
            pictures = name.endswith(".bmp") and name.split("\\")[0] in ("card", "mini") and name not in have
            if not (pictures or name in REPLACE):
                continue
            out = os.path.join(CACHE, name.replace("\\", "__"))
            with open(out, "wb") as f:
                f.write(pocarc.read_entry(joey, e, fh))
            if name == "bin#\\card_pack.bin":
                _block(out)
            (adds if pictures else reps)[e.name] = out
    if progress:
        progress(f"Füge {len(adds) // 2} Joey-Karten in Yugi ein …")
    if not applied():
        pocarc.rebuild(orig, cur, reps, additions=adds)
    _swap_loose({name.lower(): path for name, path in reps.items()})
    shutil.rmtree(CACHE, ignore_errors=True)
