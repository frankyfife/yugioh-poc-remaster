"""Game registry and cnc-ddraw installation/configuration for the three
Yu-Gi-Oh! Power of Chaos games."""
import configparser
import os
import shutil

KONAMI = r"D:\Program Files (x86)\Konami"
HERE = os.path.dirname(os.path.abspath(__file__))
CNC_DIR = os.path.join(HERE, "vendor", "cnc-ddraw-7.1.0.0")

GAMES = {
    "yugi": {
        "title": "Yugi the Destiny",
        "dir": os.path.join(KONAMI, "Yu-Gi-Oh! Power of Chaos YUGI THE DESTINY", "Version2"),
        "exe": "yugi_pc.exe",
    },
    "kaiba": {
        "title": "Kaiba the Revenge",
        "dir": os.path.join(KONAMI, "Yu-Gi-Oh! Power of Chaos KAIBA THE REVENGE"),
        "exe": "kaiba_pc.exe",
    },
    "joey": {
        "title": "Joey the Passion",
        "dir": os.path.join(KONAMI, "Yu-Gi-Oh! Power of Chaos JOEY THE PASSION"),
        "exe": "joey_pc.exe",
    },
}

# Upscaling filters offered in the launcher -> cnc-ddraw shader path.
SHADERS = {
    "FSR (scharf, empfohlen)": r"Shaders\interpolation\fsr.glsl",
    "Lanczos (scharf)": r"Shaders\interpolation\lanczos2-sharp.glsl",
    "Catmull-Rom (weich)": r"Shaders\interpolation\catmull-rom-bilinear.glsl",
    "xBRZ (Konturen, Anime-Look)": r"Shaders\xbrz\xbrz-freescale-multipass.glsl",
    "Bilinear": r"Shaders\interpolation\bilinear.glsl",
    "Pixelgenau (Nearest)": r"Shaders\nearest-neighbor.glsl",
}

DEFAULT_VIDEO = {
    "mode": "borderless",       # borderless | window | fullscreen
    "shader": "FSR (scharf, empfohlen)",
    "aspect": "4:3",            # 4:3 keeps the original layout undistorted
    "integer": False,
    "vsync": True,
    "maxfps": -1,               # -1 = monitor refresh rate
    "gamepad": True,            # HD renderer: Xbox controller steers the mouse
    "widescreen": "extend",     # HD renderer: extend | black | stretch
    "hd_text": True,            # HD renderer: re-render GDI text at high resolution
    "hide_overlays": False,     # HD renderer: leave out cut-ins and banners (sound stays)
    "share_cards": True,        # HD renderer: keep the cards of every game and share them
    "table_tilt": 30,           # HD renderer: 2.5D duel table, tilt in degrees (0 = top view)
    "table_fov": 60,            # ... and the camera's vertical field of view in degrees
    "table": True,              # HD renderer: duel split view, board in 3D
    "table_bg": "frost",        # ... around the board: board (blurred) | color | frost
    "table_color": "#203040",
    "table_fx": True,           # ... faint mist and golden glints behind the frosted glass
    "table_hand": True,         # ... whole hand cards in front of / behind the board
    "table_hand_scale": 100,    # ... their size in percent
    "table_board_scale": 100,   # ... the board's size in percent
    "table_depth": 14,          # ... thickness of the glass board (0 = flat)
    "full_deck": True,          # HD renderer: Yugi gets all 771 cards (Joey's pictures needed)
}

# What the HD renderer shows beside the 4:3 picture.
# Around the 3D board.
TABLE_BG = {"board": 0, "color": 1, "frost": 2}
TABLE_BG_NAMES = {"Milchglas": "frost", "Farbe": "color", "Brett unscharf": "board"}

WIDESCREEN = {
    "Erweitertes Bild (empfohlen)": "extend",
    "Schwarze Ränder": "black",
    "Strecken (verzerrt)": "stretch",
}


# Renderers the launcher can install as ddraw.dll.
RENDERERS = {
    "HD-Renderer (KI-Grafik, 4K)": "hd",
    "Klassisch hochskaliert (cnc-ddraw)": "cnc",
    "Original (800×600, Moduswechsel)": "off",
}
POCRENDER_DLL = os.path.join(HERE, "bin", "pocrender", "ddraw.dll")
HD_ENGINE = {"joey", "yugi", "kaiba"}   # games whose engine functions pocrender knows


def hd_available(key):
    return (key in HD_ENGINE and os.path.isfile(POCRENDER_DLL)
            and os.path.isfile(os.path.join(HERE, "hd", key, "index.tsv")))


def exe_path(key):
    g = GAMES[key]
    return os.path.join(g["dir"], g["exe"])


def installed(key):
    return os.path.isfile(os.path.join(GAMES[key]["dir"], "ddraw.dll"))


PROXY_DLL = os.path.join(CNC_DIR, "proxy", "winmm.dll")


def _same_file(a, b):
    return os.path.isfile(a) and os.path.isfile(b) and open(a, "rb").read() == open(b, "rb").read()


def install_wrapper(key, renderer="cnc"):
    """Copy cnc-ddraw or pocrender (renderer "hd") next to the game exe as
    ddraw.dll. Never overwrites a foreign ddraw.dll.

    The games load ddraw.dll by its full system path, so the local copy is
    pulled in through cnc-ddraw's winmm.dll proxy (the exe imports winmm)."""
    d = GAMES[key]["dir"]
    dst = os.path.join(d, "ddraw.dll")
    ours = (_same_file(dst, os.path.join(CNC_DIR, "ddraw.dll")) or _same_file(dst, POCRENDER_DLL)
            or os.path.exists(os.path.join(d, "ddraw.ini")) or os.path.exists(os.path.join(d, "pocrender.ini")))
    if os.path.exists(dst) and not ours:
        raise RuntimeError(f"Fremde ddraw.dll in {d} gefunden - nicht ueberschrieben.")
    proxy = os.path.join(d, "winmm.dll")
    if os.path.exists(proxy) and not _same_file(proxy, PROXY_DLL):
        raise RuntimeError(f"Fremde winmm.dll in {d} gefunden - nicht ueberschrieben.")
    shutil.copy2(POCRENDER_DLL if renderer == "hd" else os.path.join(CNC_DIR, "ddraw.dll"), dst)
    shutil.copy2(PROXY_DLL, proxy)
    if not os.path.exists(os.path.join(d, "ddraw.ini")):
        shutil.copy2(os.path.join(CNC_DIR, "ddraw.ini"), os.path.join(d, "ddraw.ini"))
    shutil.copytree(os.path.join(CNC_DIR, "Shaders"), os.path.join(d, "Shaders"), dirs_exist_ok=True)


def uninstall_wrapper(key):
    d = GAMES[key]["dir"]
    proxy = os.path.join(d, "winmm.dll")
    if _same_file(proxy, PROXY_DLL):
        os.remove(proxy)
    for f in ("ddraw.dll", "ddraw.ini", "pocrender.ini"):
        p = os.path.join(d, f)
        if os.path.exists(p):
            os.remove(p)
    shutil.rmtree(os.path.join(d, "Shaders"), ignore_errors=True)


def write_video_config(key, video):
    """Rewrite the [ddraw] section of the game's ddraw.ini from launcher settings."""
    path = os.path.join(GAMES[key]["dir"], "ddraw.ini")
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    cp.optionxform = str
    cp.read(path, encoding="utf-8")
    s = cp["ddraw"]
    mode = video["mode"]
    s["fullscreen"] = "true" if mode in ("borderless", "fullscreen") else "false"
    s["windowed"] = "true" if mode in ("borderless", "window") else "false"
    s["border"] = "false" if mode == "borderless" else "true"
    s["width"] = "0"
    s["height"] = "0"
    s["maintas"] = "true"
    s["aspect_ratio"] = video["aspect"]
    s["boxing"] = "true" if video["integer"] else "false"
    s["vsync"] = "true" if video["vsync"] else "false"
    s["maxfps"] = str(video["maxfps"])
    s["renderer"] = "opengl"    # libretro shaders need the OpenGL renderer
    s["shader"] = SHADERS.get(video["shader"], SHADERS[DEFAULT_VIDEO["shader"]])
    s["adjmouse"] = "true"
    s["nonexclusive"] = "true"
    s["savesettings"] = "0"     # the launcher owns these settings
    s["singlecpu"] = "true"
    s["toggle_borderless"] = "true"
    s["screenshotdir"] = r".\Screenshots" + "\\"
    with open(path, "w", encoding="utf-8") as f:
        cp.write(f, space_around_delimiters=False)


# The HD renderer keeps each game's cards here (<game>_trunk.bin) and shares them.
TRUNK_DIR = os.path.join(HERE, "shared")

# The games' save files: Joey and Kaiba share one, Yugi has its own.
SAVE_FILES = {
    "common": os.path.join(KONAMI, "Yu-Gi-Oh! Power of Chaos Common", "system.dat"),
    "yugi_folder": os.path.join(KONAMI, "Yu-Gi-Oh! Power of Chaos YUGI THE DESTINY", "Yu-Gi-Oh! Power of Chaos Common", "system.dat"),
}
SAVE_BACKUP_DIR = os.path.join(HERE, "backup", "saves")


def backup_saves(keep=20):
    """Copy the save files to backup/saves (kept: the newest `keep` per file)."""
    import time
    os.makedirs(SAVE_BACKUP_DIR, exist_ok=True)
    stamp = time.strftime("%Y%m%d_%H%M%S")
    files = dict(SAVE_FILES, **{f"trunk_{g}": os.path.join(TRUNK_DIR, f"{g}_trunk.bin") for g in GAMES})
    for name, path in files.items():
        if not os.path.isfile(path):
            continue
        old = sorted(f for f in os.listdir(SAVE_BACKUP_DIR) if f.startswith(f"system_{name}_"))
        with open(path, "rb") as f:
            data = f.read()
        if old:
            with open(os.path.join(SAVE_BACKUP_DIR, old[-1]), "rb") as f:
                if f.read() == data:
                    continue    # unchanged since the last backup
        with open(os.path.join(SAVE_BACKUP_DIR, f"system_{name}_{stamp}.dat"), "wb") as f:
            f.write(data)
        old.append(f"system_{name}_{stamp}.dat")
        for f in old[:-keep]:
            os.remove(os.path.join(SAVE_BACKUP_DIR, f))


def write_render_config(key, video):
    """Write pocrender.ini (HD renderer) from launcher settings."""
    filt = {"Pixelgenau (Nearest)": 0, "Bilinear": 1}.get(video["shader"], 2)
    lines = ["[render]", "hd=1", f"filter={filt}", f"vsync={1 if video['vsync'] else 0}",
             "cursor=hd",                # the game's cursor pictures in HD, drawn at the mouse
             f"gamepad={1 if video.get('gamepad', True) else 0}",
             f"sides={0 if video.get('widescreen') == 'black' else 1}",
             f"hd_text={1 if video.get('hd_text', True) else 0}",
             f"hide_overlays={1 if video.get('hide_overlays', False) else 0}",
             f"stretch={1 if video.get('widescreen') == 'stretch' else 0}",
             f"table_tilt={int(video.get('table_tilt', 30))}",
             f"table_fov={int(video.get('table_fov', 60))}",
             f"table={1 if video.get('table', True) else 0}",
             f"table_bg={TABLE_BG.get(video.get('table_bg', 'frost'), 2)}",
             f"table_color={video.get('table_color', '#203040').lstrip('#')}",
             f"table_fx={1 if video.get('table_fx', True) else 0}",
             f"table_hand={1 if video.get('table_hand', True) else 0}",
             f"table_hand_scale={int(video.get('table_hand_scale', 100))}",
             f"table_board_scale={int(video.get('table_board_scale', 100))}",
             f"table_depth={int(video.get('table_depth', 14))}",
             f"hd_dir={os.path.join(HERE, 'hd', key)}"]
    if video.get("share_cards", True):
        os.makedirs(TRUNK_DIR, exist_ok=True)
        lines += ["fix_saves=1", f"trunk_dir={TRUNK_DIR}"]
    else:
        lines += ["fix_saves=0"]
    if key == "yugi" and video.get("full_deck", True):
        lines.append("full_deck=1")
    with open(os.path.join(GAMES[key]["dir"], "pocrender.ini"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
