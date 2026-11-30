"""Custom background music: converts user audio files with ffmpeg and
rebuilds the game's Voice.dat with them. The untouched original is kept as
Voice.dat.orig and is always the source of a rebuild."""
import hashlib
import os
import shutil
import struct
import subprocess

import pocarc
from poc_games import GAMES, HERE

FFMPEG_CANDIDATES = [
    r"D:\Program Files (x86)\ffmpeg\bin\ffmpeg.exe",
    os.path.join(HERE, "vendor", "ffmpeg.exe"),
]
CACHE = os.path.join(HERE, "music_cache")
AUDIO_TYPES = [("Audio", "*.mp3 *.flac *.ogg *.opus *.wav *.m4a *.aac *.wma"), ("Alle Dateien", "*.*")]

# Friendly names for the stream tracks (file name -> label). Unknown files
# fall back to their file name.
LABELS = {
    "menu.wav": "Hauptmenü", "m_menu.wav": "Hauptmenü", "m_title.wav": "Hauptmenü",
    "stage1.wav": "Duell 1", "stage2.wav": "Duell 2",
    "m_duel1.wav": "Duell 1", "m_duel2.wav": "Duell 2", "m_duel3.wav": "Duell 3",
    "lp_yuri.wav": "Duell – du führst", "m_yuri.wav": "Duell – du führst",
    "lp_furi.wav": "Duell – du liegst zurück", "m_furi.wav": "Duell – du liegst zurück",
    "kaban.wav": "Deckaufbau", "m_kaban.wav": "Deckaufbau",
    "j_hg.wav": "Schere-Stein-Papier", "m_jyank.wav": "Schere-Stein-Papier",
    "j_win.wav": "Jingle: Sieg", "m_win.wav": "Jingle: Sieg",
    "j_lose.wav": "Jingle: Niederlage", "m_lose.wav": "Jingle: Niederlage",
    "j_get.wav": "Jingle: Karte erhalten", "m_get.wav": "Jingle: Karte erhalten",
    "j_bm.wav": "Jingle: Schwarzer Magier", "m_blue.wav": "Jingle: Blauäugiger w. Drache",
    "m_red.wav": "Jingle: Rotäugiger s. Drache", "m_ulti.wav": "Jingle: Ultimativer Drache",
    "m_summon.wav": "Jingle: Beschwörung", "m_sum.wav": "Jingle: Beschwörung",
    "tutomenu.wav": "Tutorial-Menü", "m_tutome.wav": "Tutorial-Menü",
    "tutorial.wav": "Tutorial", "m_tuto.wav": "Tutorial",
    "install.wav": "Installation",
}
SKIP = {"_dummy.wav"}


def ffmpeg():
    for p in FFMPEG_CANDIDATES:
        if os.path.isfile(p):
            return p
    found = shutil.which("ffmpeg")
    if found:
        return found
    raise RuntimeError("ffmpeg wurde nicht gefunden.")


def voice_paths(key):
    d = GAMES[key]["dir"]
    return os.path.join(d, "Voice.dat"), os.path.join(d, "Voice.dat.orig")


def original_archive(key):
    cur, orig = voice_paths(key)
    return orig if os.path.exists(orig) else cur


def tracks(key):
    """[(archive name, file name, label, seconds)] for the game's music."""
    path = original_archive(key)
    out = []
    with open(path, "rb") as f:
        for e in pocarc.read_index(path):
            parts = e.name.lower().split("\\")
            if len(parts) < 2 or parts[-2] != "stream" or parts[-1] in SKIP:
                continue
            f.seek(e.offset + 22)
            ch, rate = struct.unpack("<HI", f.read(6))
            secs = (e.size - 44) / max(1, rate * ch * 2)
            out.append((e.name, parts[-1], LABELS.get(parts[-1], parts[-1]), secs))
    order = list(LABELS)
    out.sort(key=lambda t: (t[2].startswith("Jingle"), order.index(t[1]) if t[1] in order else 999))
    return out


# A track can also be an original piece of any of the three games, written as
# "orig:<game>:<archive name>".
ORIG_PREFIX = "orig:"


def orig_spec(game, archive_name):
    return f"{ORIG_PREFIX}{game}:{archive_name}"


def all_tracks():
    """[(game, archive name, file name, label, seconds)] of all three games."""
    out = []
    for g in GAMES:
        try:
            out += [(g,) + t for t in tracks(g)]
        except OSError:
            pass   # game not installed
    return out


def describe(source):
    """Short text for a track source (own file or original piece)."""
    if source.startswith(ORIG_PREFIX):
        game, name = source[len(ORIG_PREFIX):].split(":", 1)
        fname = name.lower().split("\\")[-1]
        return f"{GAMES[game]['title']}: {LABELS.get(fname, fname)}"
    return os.path.basename(source)


def _extract_original(source):
    """The original WAV of another (or the same) game, from its untouched archive."""
    game, name = source[len(ORIG_PREFIX):].split(":", 1)
    path = original_archive(game)
    os.makedirs(CACHE, exist_ok=True)
    out = os.path.join(CACHE, "orig_" + hashlib.sha1(source.encode()).hexdigest()[:16] + ".wav")
    if not os.path.exists(out):
        entry = next((e for e in pocarc.read_index(path) if e.name == name), None)
        if entry is None:
            raise RuntimeError(f"Stück nicht gefunden: {describe(source)}")
        with open(out + ".tmp", "wb") as f:
            f.write(pocarc.read_entry(path, entry))
        os.replace(out + ".tmp", out)
    return out


def _clean_wav(src, dst):
    """Rewrite a PCM WAV as a bare 44-byte fmt+data file like the originals."""
    with open(src, "rb") as f:
        d = f.read()
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(d):
        cid, ln = d[pos:pos + 4], struct.unpack("<I", d[pos + 4:pos + 8])[0]
        body = d[pos + 8:pos + 8 + ln]
        if cid == b"fmt ":
            fmt = body[:16]
        elif cid == b"data":
            data = body
        pos += 8 + ln + (ln & 1)
    if fmt is None or data is None:
        raise ValueError(f"Ungültige WAV-Ausgabe: {src}")
    fmt = struct.pack("<H", 1) + fmt[2:16]
    with open(dst, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE")
        f.write(b"fmt " + struct.pack("<I", 16) + fmt)
        f.write(b"data" + struct.pack("<I", len(data)) + data)


def convert(src, normalize=True):
    """Convert any audio file to 44.1 kHz 16-bit stereo PCM. Cached by source
    path, size, mtime and options. Original pieces of the games are used as
    they are (they already have the game's format)."""
    if src.startswith(ORIG_PREFIX):
        return _extract_original(src)
    st = os.stat(src)
    tag = hashlib.sha1(f"{os.path.abspath(src)}|{st.st_size}|{st.st_mtime_ns}|{normalize}".encode()).hexdigest()[:16]
    os.makedirs(CACHE, exist_ok=True)
    out = os.path.join(CACHE, tag + ".wav")
    if os.path.exists(out):
        return out
    raw = out + ".raw.wav"
    cmd = [ffmpeg(), "-hide_banner", "-loglevel", "error", "-y", "-i", src, "-vn", "-map_metadata", "-1",
           "-ac", "2", "-ar", "44100", "-c:a", "pcm_s16le", "-fflags", "+bitexact", "-flags:a", "+bitexact"]
    if normalize:
        cmd += ["-af", "loudnorm=I=-18:TP=-1.5:LRA=11"]
    cmd.append(raw)
    r = subprocess.run(cmd, capture_output=True, text=True, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    if r.returncode:
        raise RuntimeError(f"ffmpeg-Fehler bei {os.path.basename(src)}:\n{r.stderr.strip()[-500:]}")
    _clean_wav(raw, out)
    os.remove(raw)
    return out


def apply(key, assignments, normalize=True, progress=None):
    """assignments: {track file name: user audio path}. Empty = restore original."""
    cur, orig = voice_paths(key)
    by_file = {t[1]: t[0] for t in tracks(key)}
    if not os.path.exists(orig):
        shutil.copy2(cur, orig)
    reps = {}
    items = [(f, p) for f, p in assignments.items() if p and f in by_file]
    for i, (f, p) in enumerate(items):
        if progress:
            progress(f"Konvertiere {os.path.basename(p)} ({i + 1}/{len(items)}) …")
        reps[by_file[f]] = convert(p, normalize)
    if not reps:
        if progress:
            progress("Stelle Originalmusik wieder her …")
        shutil.copy2(orig, cur)
        return
    if progress:
        progress("Schreibe Voice.dat …")
    pocarc.rebuild(orig, cur, reps)


def signature(assignments, normalize):
    """Identifies an applied music state so the launcher knows when to rebuild."""
    parts = [str(normalize)]
    for f in sorted(assignments):
        p = assignments[f]
        if p and p.startswith(ORIG_PREFIX):
            parts.append(f"{f}={p}")
        elif p and os.path.exists(p):
            st = os.stat(p)
            parts.append(f"{f}={os.path.abspath(p)}|{st.st_size}|{st.st_mtime_ns}")
    return hashlib.sha1("\n".join(parts).encode()).hexdigest()
