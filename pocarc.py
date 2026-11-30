"""Reader/writer for the KCEJYUGI archives (data.dat, Voice.dat) used by
Yu-Gi-Oh! Power of Chaos.

Layout: b"KCEJYUGI", u32 count, then `count` entries of 268 bytes
(256-byte nibble-swapped path, u32 offset, u32 size, u32 stored size),
followed by the file data in entry order. Entries whose stored size is
smaller than their size are LZSS-compressed; equal sizes mean raw data.

Command line:
    python pocarc.py list    <archive>
    python pocarc.py extract <archive> <outdir>
"""
import os
import struct
import sys

MAGIC = b"KCEJYUGI"
ENTRY = 268
NAME_LEN = 256


def _swap(b):
    return bytes(((x >> 4) | (x << 4)) & 0xFF for x in b)


class Entry:
    __slots__ = ("name", "offset", "size", "stored")

    def __init__(self, name, offset, size, stored):
        self.name, self.offset, self.size, self.stored = name, offset, size, stored

    @property
    def compressed(self):
        return self.stored < self.size


def read_index(path):
    with open(path, "rb") as f:
        head = f.read(12)
        if head[:8] != MAGIC:
            raise ValueError(f"{path}: kein KCEJYUGI-Archiv")
        count = struct.unpack("<I", head[8:])[0]
        raw = f.read(ENTRY * count)
    entries = []
    for i in range(count):
        e = raw[i * ENTRY:(i + 1) * ENTRY]
        name = _swap(e[:NAME_LEN]).split(b"\0")[0].decode("cp932")
        entries.append(Entry(name, *struct.unpack("<III", e[NAME_LEN:])))
    return entries


def lzss_decompress(src, size):
    """Okumura-style LZSS: flag byte (LSB first, 1 = literal), 4 KB window
    starting at 0xFEE, matches as 12-bit position + 4-bit length (+3)."""
    win = bytearray(4096)
    r = 0xFEE
    out = bytearray()
    i, n = 0, len(src)
    flags = 0
    while len(out) < size and i < n:
        flags >>= 1
        if not flags & 0x100:
            flags = src[i] | 0xFF00
            i += 1
            if i >= n:
                break
        if flags & 1:
            c = src[i]
            i += 1
            out.append(c)
            win[r] = c
            r = (r + 1) & 0xFFF
        else:
            if i + 1 >= n:
                break
            lo, hi = src[i], src[i + 1]
            i += 2
            pos = lo | ((hi & 0xF0) << 4)
            for k in range((hi & 0x0F) + 3):
                c = win[(pos + k) & 0xFFF]
                out.append(c)
                win[r] = c
                r = (r + 1) & 0xFFF
    return bytes(out[:size])


YGA_MAGIC = b"yga\0"


def yga_decode(data):
    """Decodes a .yga image (24-byte header: magic, width, height, mode,
    raw size, stored size; then BGRA rows, LZSS-compressed when mode == 1).
    Returns (width, height, BGRA bytes)."""
    if data[:4] != YGA_MAGIC:
        raise ValueError("keine YGA-Datei")
    w, h, mode, usize, _csize = struct.unpack("<iiiii", data[4:24])
    px = lzss_decompress(data[24:], usize) if mode == 1 else data[24:24 + usize]
    return w, h, px.ljust(w * h * 4, b"\0")


def yga_encode(w, h, bgra):
    """Uncompressed .yga (mode 0), which the engine also accepts."""
    return YGA_MAGIC + struct.pack("<iiiii", w, h, 0, len(bgra), 0) + bgra


def read_entry(path, entry, fh=None):
    f = fh or open(path, "rb")
    try:
        f.seek(entry.offset)
        data = f.read(entry.stored)
    finally:
        if fh is None:
            f.close()
    return lzss_decompress(data, entry.size) if entry.compressed else data


def rebuild(src_path, dst_path, replacements, progress=None, additions=None):
    """Write a copy of `src_path` to `dst_path`, replacing the data of entries
    named in `replacements` ({archive name: file path}) with raw files and
    adding the entries in `additions` (same form; the index stays sorted, the
    game looks names up by binary search).
    Unchanged entries are copied verbatim (compressed entries stay compressed)."""
    entries = read_index(src_path)
    lower = {k.lower(): v for k, v in replacements.items()}
    names = {e.name.lower() for e in entries}
    missing = set(lower) - names
    if missing:
        raise KeyError(f"Nicht im Archiv: {sorted(missing)}")
    for name, path in (additions or {}).items():
        if name.lower() in names:
            raise KeyError(f"Schon im Archiv: {name}")
        entries.append(Entry(name, 0, 0, 0))
        lower[name.lower()] = path
    entries.sort(key=lambda e: e.name)
    if [e.name.lower() for e in entries] != sorted(e.name.lower() for e in entries):
        raise ValueError("Archivnamen lassen sich nicht eindeutig sortieren")

    offset = 12 + ENTRY * len(entries)
    plan = []
    for e in entries:
        rep = lower.get(e.name.lower())
        size = os.path.getsize(rep) if rep else e.stored
        plan.append((e, rep, offset, size))
        offset += size

    tmp = dst_path + ".tmp"
    with open(src_path, "rb") as src, open(tmp, "wb") as out:
        out.write(MAGIC + struct.pack("<I", len(entries)))
        for e, rep, off, size in plan:
            name = _swap(e.name.encode("cp932")).ljust(NAME_LEN, b"\0")
            usize = size if rep else e.size
            out.write(name + struct.pack("<III", off, usize, size))
        for i, (e, rep, off, size) in enumerate(plan):
            if rep:
                with open(rep, "rb") as r:
                    _copy(r, out, size)
            else:
                src.seek(e.offset)
                _copy(src, out, size)
            if progress:
                progress(i + 1, len(plan))
    os.replace(tmp, dst_path)


def _copy(src, dst, n, chunk=1 << 20):
    while n:
        b = src.read(min(chunk, n))
        if not b:
            raise IOError("Unerwartetes Dateiende")
        dst.write(b)
        n -= len(b)


def main(argv):
    if len(argv) >= 2 and argv[0] == "list":
        for e in read_index(argv[1]):
            print(f"{e.size:>10} {e.stored:>10} {e.name}")
    elif len(argv) >= 3 and argv[0] == "extract":
        entries = read_index(argv[1])
        with open(argv[1], "rb") as f:
            for e in entries:
                dst = os.path.join(argv[2], *e.name.split("\\"))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                with open(dst, "wb") as o:
                    o.write(read_entry(argv[1], e, f))
        print(f"{len(entries)} Dateien entpackt.")
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
