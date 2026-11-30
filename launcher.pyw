"""Yu-Gi-Oh! Power of Chaos Remaster - Launcher for all three games (Qt)."""
import configparser
import json
import os
import subprocess
import sys
import threading
import winsound

# pythonw has no console: errors (also native crashes) go to launcher_error.log.
if sys.stderr is None:
    import faulthandler
    sys.stderr = sys.stdout = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "launcher_error.log"),
                                   "w", encoding="utf-8", buffering=1)
    faulthandler.enable(sys.stderr)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# Qt (PySide6) comes with the remaster in lib\, so no installed copy is needed.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import pocarc  # noqa: E402
import poc_games as games  # noqa: E402
import poc_fulldeck as fulldeck  # noqa: E402
import poc_music as music  # noqa: E402

from PySide6.QtCore import QObject, Qt, QTimer, Signal  # noqa: E402
from PySide6.QtGui import QColor, QIcon, QPixmap  # noqa: E402
from PySide6.QtWidgets import (  # noqa: E402
    QAbstractItemView, QApplication, QCheckBox, QColorDialog, QComboBox, QDialog, QFileDialog, QFrame, QGridLayout,
    QHBoxLayout, QHeaderView, QLabel, QLineEdit, QMainWindow, QMessageBox, QPushButton, QSlider, QTabWidget,
    QTreeWidget, QTreeWidgetItem, QVBoxLayout, QWidget)

SETTINGS = os.path.join(games.HERE, "settings.json")
COVERS = os.path.join(games.HERE, "assets", "covers")
COVER_SRC = {
    "yugi": ("data.dat", r"y\title\title1.bmp"),
    "kaiba": ("Data.dat", r"k\title\title_e.bmp"),
    "joey": ("data.dat", r"j\title\title_1_e.bmp"),
}
LANGUAGES = {
    "Standard (Installation)": "",
    "Deutsch": "-Lger", "English": "-Leng", "Français": "-Lfra",
    "Italiano": "-Lita", "Español": "-Lspa", "日本語": "-Ljpn",
}
MODES = {"Randloses Vollbild": "borderless", "Fenster": "window", "Exklusives Vollbild": "fullscreen"}

DEFAULTS = {
    "game": "yugi",
    "wrapper": True,
    "renderer": "hd",
    "video": dict(games.DEFAULT_VIDEO),
    "speedy": False,
    "showfps": False,
    "nosound": False,
    "language": "Standard (Installation)",
    "extra": "",
    "normalize": True,
    "hide_launcher": True,
    "music": {k: {} for k in games.GAMES},
    "music_applied": {},
}

BG, PANEL, FG, MUTED, GOLD, ACCENT = "#14111c", "#1f1a2b", "#ece6d6", "#9a91ab", "#d9a944", "#7b3fbf"
STYLE = f"""
QWidget {{ background: {BG}; color: {FG}; font-family: 'Segoe UI'; font-size: 10pt; }}
QTabWidget::pane {{ background: {PANEL}; border: none; border-radius: 6px; }}
QTabBar::tab {{ background: {PANEL}; color: {MUTED}; padding: 8px 18px; margin-right: 2px;
               border-top-left-radius: 6px; border-top-right-radius: 6px; }}
QTabBar::tab:selected {{ background: {ACCENT}; color: white; }}
QFrame#panel, QWidget#panel {{ background: {PANEL}; }}
QLabel#head {{ color: {GOLD}; font-family: 'Segoe UI Semibold'; font-size: 17pt; background: transparent; }}
QLabel#muted {{ color: {MUTED}; font-size: 9pt; background: transparent; }}
QLabel {{ background: transparent; }}
QCheckBox {{ background: transparent; spacing: 8px; }}
QCheckBox::indicator {{ width: 14px; height: 14px; border: 1px solid #5a4d78; border-radius: 3px; background: #2a2338; }}
QCheckBox::indicator:checked {{ background: {GOLD}; border-color: {GOLD}; }}
QWidget#row {{ background: transparent; }}
QSlider {{ background: transparent; }}
QComboBox, QLineEdit {{ background: #2a2338; border: 1px solid #3a3150; border-radius: 4px; padding: 4px 8px; }}
QComboBox QAbstractItemView {{ background: {PANEL}; selection-background-color: {ACCENT}; }}
QPushButton {{ background: #2a2338; border: 1px solid #3a3150; border-radius: 4px; padding: 6px 12px; }}
QPushButton:hover {{ background: #352c4a; }}
QPushButton#play {{ background: {GOLD}; color: #1a1206; font-family: 'Segoe UI Semibold'; font-size: 13pt;
                    padding: 10px 30px; border: none; }}
QPushButton#play:hover {{ background: #f0c460; }}
QPushButton#play:disabled {{ background: #5a4a28; }}
QSlider::groove:horizontal {{ height: 4px; background: #3a3150; border-radius: 2px; }}
QSlider::handle:horizontal {{ background: {GOLD}; width: 14px; margin: -6px 0; border-radius: 7px; }}
QSlider::sub-page:horizontal {{ background: {ACCENT}; border-radius: 2px; }}
QTreeWidget {{ background: {PANEL}; border: none; alternate-background-color: #241e32; }}
QTreeWidget::item:selected {{ background: {ACCENT}; }}
QHeaderView::section {{ background: #2a2338; color: {GOLD}; border: none; padding: 5px; }}
QFrame#card {{ background: {PANEL}; border: 3px solid {PANEL}; border-radius: 8px; }}
QFrame#card[selected="true"] {{ border-color: {GOLD}; }}
"""


def load_settings():
    s = json.loads(json.dumps(DEFAULTS))
    try:
        with open(SETTINGS, encoding="utf-8") as f:
            data = json.load(f)
        for k, v in data.items():
            if isinstance(v, dict) and isinstance(s.get(k), dict):
                s[k].update(v)
            else:
                s[k] = v
    except (OSError, ValueError):
        pass
    if import_ingame(s):
        save_settings(s)
    return s


USER_KEYS = ("table_tilt", "table_fov", "table_hand_scale", "table_board_scale")


def import_ingame(s):
    """Board settings changed in a game (Alt + mouse; the HD renderer writes
    pocrender_user.ini next to the game): the newest ones become the
    launcher's. Returns True if anything changed."""
    found = []
    for g in games.GAMES.values():
        p = os.path.join(g["dir"], "pocrender_user.ini")
        if os.path.isfile(p):
            found.append((os.path.getmtime(p), p))
    if not found:
        return False
    cp = configparser.ConfigParser()
    cp.read(max(found)[1], encoding="utf-8")
    changed = False
    if cp.has_section("table"):
        for k in USER_KEYS:
            if cp.has_option("table", k):
                try:
                    v = int(cp.get("table", k))
                except ValueError:
                    continue
                changed |= s["video"].get(k) != v
                s["video"][k] = v
    for _, p in found:
        try:
            os.remove(p)
        except OSError:
            pass
    return changed


def save_settings(s):
    with open(SETTINGS, "w", encoding="utf-8") as f:
        json.dump(s, f, indent=2, ensure_ascii=False)


def cover_path(key):
    """Extract the title screen from the game archive once, as a thumbnail."""
    out = os.path.join(COVERS, key + ".png")
    if os.path.exists(out):
        return out
    try:
        from io import BytesIO
        from PIL import Image
        arc, name = COVER_SRC[key]
        path = os.path.join(games.GAMES[key]["dir"], arc)
        entry = next(e for e in pocarc.read_index(path) if e.name.lower() == name.lower())
        img = Image.open(BytesIO(pocarc.read_entry(path, entry))).convert("RGB")
        img.thumbnail((256, 192))
        os.makedirs(COVERS, exist_ok=True)
        img.save(out)
        return out
    except Exception:
        return None


def mmss(secs):
    return f"{int(secs) // 60}:{int(secs) % 60:02d}"


class Bridge(QObject):
    """Hands results of worker threads to the GUI thread."""
    status = Signal(str)
    call = Signal(object)


class GameCard(QFrame):
    def __init__(self, key, on_select, on_play):
        super().__init__()
        self.setObjectName("card")
        self.setCursor(Qt.PointingHandCursor)
        self.key, self.on_select, self.on_play = key, on_select, on_play
        lay = QVBoxLayout(self)
        lay.setContentsMargins(6, 6, 6, 6)
        img = QLabel()
        img.setAlignment(Qt.AlignCenter)
        p = cover_path(key)
        if p:
            img.setPixmap(QPixmap(p))
        else:
            img.setText(games.GAMES[key]["title"])
            img.setMinimumSize(256, 192)
        lay.addWidget(img)
        title = QLabel(games.GAMES[key]["title"])
        title.setAlignment(Qt.AlignCenter)
        title.setStyleSheet("font-family: 'Segoe UI Semibold'; font-size: 11pt;")
        lay.addWidget(title)

    def set_selected(self, on):
        self.setProperty("selected", "true" if on else "false")
        self.style().unpolish(self)
        self.style().polish(self)

    def mousePressEvent(self, e):
        self.on_select(self.key)

    def mouseDoubleClickEvent(self, e):
        self.on_select(self.key)
        self.on_play()


class Slider(QWidget):
    """Whole-number slider with its value next to it."""

    def __init__(self, lo, hi, value, unit):
        super().__init__()
        self.setObjectName("row")
        lay = QHBoxLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        self.s = QSlider(Qt.Horizontal)
        self.s.setRange(lo, hi)
        self.s.setValue(int(value))
        self.s.setFixedWidth(220)
        self.label = QLabel()
        self.label.setFixedWidth(52)
        self.unit = unit
        self.s.valueChanged.connect(self._show)
        lay.addWidget(self.s)
        lay.addWidget(self.label)
        lay.addStretch()
        self._show(self.s.value())

    def _show(self, v):
        self.label.setText(f"{v}{self.unit}")

    def value(self):
        return self.s.value()


class Launcher(QMainWindow):
    def __init__(self):
        super().__init__()
        self.s = load_settings()
        self.busy = False
        self.proc = None
        self.bridge = Bridge()
        self.bridge.status.connect(lambda t: self.status.setText(t))
        self.bridge.call.connect(lambda f: f())
        self.setWindowTitle("Yu-Gi-Oh! Power of Chaos – Remaster Launcher")
        self._build()
        self._select_game(self.s["game"])

    # ---------- layout ----------
    def _build(self):
        root = QWidget()
        lay = QVBoxLayout(root)
        lay.setContentsMargins(20, 14, 20, 16)
        head = QLabel("Yu-Gi-Oh! Power of Chaos · Remaster")
        head.setObjectName("head")
        lay.addWidget(head)

        cards = QHBoxLayout()
        self.cards = {}
        for key in games.GAMES:
            c = GameCard(key, self._select_game, self._play)
            cards.addWidget(c)
            self.cards[key] = c
        lay.addLayout(cards)

        tabs = QTabWidget()
        tabs.addTab(self._tab_video(), "Grafik")
        tabs.addTab(self._tab_table(), "3D-Spielbrett")
        tabs.addTab(self._tab_game(), "Spiel")
        tabs.addTab(self._tab_music(), "Musik")
        lay.addWidget(tabs, 1)

        bottom = QHBoxLayout()
        self.status = QLabel("Bereit.")
        self.status.setObjectName("muted")
        bottom.addWidget(self.status, 1)
        self.hide_cb = QCheckBox("Launcher während des Spiels ausblenden")
        self.hide_cb.setChecked(self.s["hide_launcher"])
        bottom.addWidget(self.hide_cb)
        self.play_btn = QPushButton("▶  Spielen")
        self.play_btn.setObjectName("play")
        self.play_btn.clicked.connect(self._play)
        bottom.addWidget(self.play_btn)
        lay.addLayout(bottom)
        self.setCentralWidget(root)

    def _panel(self):
        w = QWidget()
        w.setObjectName("panel")
        g = QGridLayout(w)
        g.setContentsMargins(18, 16, 18, 16)
        g.setHorizontalSpacing(16)
        g.setVerticalSpacing(8)
        g.setColumnStretch(2, 1)
        return w, g

    @staticmethod
    def _row(g, label, widget, hint=None):
        r = g.rowCount()
        g.addWidget(QLabel(label), r, 0)
        g.addWidget(widget, r, 1)
        if hint:
            h = QLabel(hint)
            h.setObjectName("muted")
            g.addWidget(h, r, 2)
        return widget

    @staticmethod
    def _combo(items, current):
        c = QComboBox()
        c.addItems(list(items))
        if current in items:
            c.setCurrentText(current)
        return c

    @staticmethod
    def _check(text, on):
        c = QCheckBox(text)
        c.setChecked(bool(on))
        return c

    @staticmethod
    def _note(g, text):
        n = QLabel(text)
        n.setObjectName("muted")
        n.setWordWrap(True)
        g.addWidget(n, g.rowCount(), 0, 1, 3)
        g.setRowStretch(g.rowCount(), 1)

    def _tab_video(self):
        v = self.s["video"]
        w, g = self._panel()
        renderer = self.s.get("renderer") or "hd"
        self.renderer = self._row(g, "Renderer", self._combo(games.RENDERERS, next(k for k, r in games.RENDERERS.items() if r == renderer)),
                                  "HD: KI-hochskalierte Karten und Grafiken, immer randlos")
        self.mode = self._row(g, "Anzeigemodus", self._combo(MODES, next((k for k, m in MODES.items() if m == v["mode"]), "Randloses Vollbild")),
                              "Alt+Enter wechselt im Spiel zwischen Fenster und Randlos")
        self.shader = self._row(g, "Skalierungsfilter", self._combo(games.SHADERS, v["shader"] if v["shader"] in games.SHADERS else games.DEFAULT_VIDEO["shader"]),
                                "FSR für gemalte Grafik, xBRZ für harte Anime-Konturen")
        self.integer = self._row(g, "Ganzzahlig skalieren", self._check("Nur ganzzahlige Faktoren (in 4K: 3× = 2400×1800)", v["integer"]), "pixelgenau, aber kleiner")
        self.vsync = self._row(g, "VSync", self._check("An (kein Tearing)", v["vsync"]))
        self.gamepad = self._row(g, "Gamepad", self._check("Xbox-Controller steuert Zeiger und Klicks", v.get("gamepad", True)),
                                 "Stick: Zeiger · A/B: Klick · LB/RB: Scrollen · Start/Back: Enter/Esc")
        ws = v.get("widescreen", "extend")
        self.widescreen = self._row(g, "Breitbild", self._combo(games.WIDESCREEN, next((k for k, x in games.WIDESCREEN.items() if x == ws), next(iter(games.WIDESCREEN)))),
                                    "HD-Renderer: was neben dem 4:3-Bild zu sehen ist")
        self.hdtext = self._row(g, "HD-Texte", self._check("Texte in hoher Auflösung neu zeichnen", v.get("hd_text", True)),
                                "Kartentexte, Namen, Werte – nur wo das Original exakt nachgebildet wird")
        self.hideov = self._row(g, "Einblendungen", self._check("Charakter-Auftritte, Cut-ins und Banner ausblenden", v.get("hide_overlays", False)),
                                "Alle Spiele, HD-Renderer: Ton bleibt; das 3D-Brett muss dafür nicht mehr umschalten")
        self._note(g, "Außerhalb des 3D-Spielbretts bleibt das Spielbild 4:3; die Breitbild-Ränder setzen die aktuelle Szene unscharf fort. "
                      "Der HD-Renderer nutzt den Filter für alles, was (noch) keine HD-Fassung hat.")
        return w

    def _tab_table(self):
        v = self.s["video"]
        w, g = self._panel()
        self.table = self._row(g, "3D-Spielbrett", self._check("Im Duell: Kartenanzeige links, Brett in 3D daneben", v.get("table", True)),
                               "HD-Renderer")
        self.tilt = self._row(g, "Neigung", Slider(0, 70, v.get("table_tilt", 30), "°"), "0° = Draufsicht · im Spiel: Alt + Ziehen")
        self.fov = self._row(g, "Sichtfeld (FOV)", Slider(20, 120, v.get("table_fov", 60), "°"), "weiter = stärkere Perspektive · Alt + Mausrad")
        self.boardscale = self._row(g, "Brettgröße", Slider(50, 150, v.get("table_board_scale", 100), " %"), "Alt + Strg + Mausrad")
        self.depth = self._row(g, "Glastiefe", Slider(0, 60, v.get("table_depth", 14), ""), "Dicke der Glasplatte · 0 = flach")
        self.tablehand = self._row(g, "Handkarten", self._check("Ganze Handkarten zeigen (eigene vorne, Gegner-Rückseiten hinten)", v.get("table_hand", True)))
        self.handscale = self._row(g, "Kartengröße", Slider(50, 200, v.get("table_hand_scale", 100), " %"), "Alt + Umschalt + Mausrad")
        bgw = QWidget()
        bgw.setObjectName("row")
        bl = QHBoxLayout(bgw)
        bl.setContentsMargins(0, 0, 0, 0)
        self.tablebg = self._combo(games.TABLE_BG_NAMES, next((k for k, x in games.TABLE_BG_NAMES.items() if x == v.get("table_bg", "frost")), "Milchglas"))
        bl.addWidget(self.tablebg)
        self.tablecolor = v.get("table_color", "#203040")
        self.colorbtn = QPushButton()
        self.colorbtn.setFixedWidth(40)
        self.colorbtn.clicked.connect(self._pick_table_color)
        self._show_color()
        bl.addWidget(self.colorbtn)
        self.tablefx = self._check("Nebel && Glitzer", v.get("table_fx", True))
        bl.addWidget(self.tablefx)
        bl.addStretch()
        self._row(g, "Hintergrund", bgw, "rund um das Brett; die Farbe gilt für Farbe und Milchglas")
        self._note(g, "Bei Einblendungen über das ganze Bild (Duell-Start, Banner, Charakter-Auftritte, Dialoge) gleitet das Bild "
                      "kurz in die normale 4:3-Ansicht. Im Spiel geänderte Werte gelten bis zum Spielende.")
        return w

    def _show_color(self):
        self.colorbtn.setStyleSheet(f"background: {self.tablecolor}; border: 1px solid #3a3150;")

    def _pick_table_color(self):
        c = QColorDialog.getColor(QColor(self.tablecolor), self, "Hintergrundfarbe des 3D-Bretts")
        if c.isValid():
            self.tablecolor = c.name()
            self._show_color()

    def _tab_game(self):
        v = self.s["video"]
        w, g = self._panel()
        self.speedy = self._row(g, "Turbo", self._check("Doppelte Spielgeschwindigkeit (-speedy, 60 statt 30 Ticks)", self.s["speedy"]),
                                "alles läuft 2× so schnell – kein flüssigeres Bild")
        self.showfps = self._row(g, "FPS-Anzeige", self._check("Zähler oben links einblenden (-fps)", self.s["showfps"]))
        self.language = self._row(g, "Sprache", self._combo(LANGUAGES, self.s["language"]), "Texte; die Sprachausgabe bleibt wie installiert")
        self.nosound = self._row(g, "Ton", self._check("Ohne Ton starten (-nosound)", self.s["nosound"]))
        self.extra = self._row(g, "Weitere Parameter", QLineEdit(self.s["extra"]), "-16 / -24 / -32 (Farbtiefe) nur ohne HD-Renderer")
        self.sharecards = self._row(g, "Karten & Spielstände", self._check("Gesammelte Karten behalten und zwischen den Spielen teilen", v.get("share_cards", True)),
                                    "HD-Renderer; schaltet in Joey „Ganzes PoC-Kartenset“ frei")
        self.fulldeck = self._row(g, "Yugi: Full Deck", self._check("Alle 771 Karten der Serie in Yugi the Destiny", v.get("full_deck", True)),
                                  "HD-Renderer; übernimmt Joeys Kartenbilder in Yugis data.dat")
        self.cmd_label = QLabel()
        self.cmd_label.setObjectName("muted")
        self.cmd_label.setStyleSheet("font-family: Consolas;")
        self._row(g, "Befehlszeile", self.cmd_label)
        g.setRowStretch(g.rowCount(), 1)
        for c in (self.speedy, self.showfps, self.nosound):
            c.toggled.connect(self._update_cmd)
        self.language.currentTextChanged.connect(self._update_cmd)
        self.extra.textChanged.connect(self._update_cmd)
        return w

    def _tab_music(self):
        w = QWidget()
        w.setObjectName("panel")
        lay = QVBoxLayout(w)
        lay.setContentsMargins(12, 12, 12, 12)
        self.tree = QTreeWidget()
        self.tree.setHeaderLabels(["Stück", "Original", "Wird gespielt"])
        self.tree.setRootIsDecorated(False)
        self.tree.setAlternatingRowColors(True)
        self.tree.setSelectionMode(QAbstractItemView.SingleSelection)
        self.tree.header().setSectionResizeMode(2, QHeaderView.Stretch)
        self.tree.setColumnWidth(0, 240)
        self.tree.setColumnWidth(1, 80)
        self.tree.itemDoubleClicked.connect(lambda *_: self._pick_music())
        lay.addWidget(self.tree, 1)
        btns = QHBoxLayout()
        for text, fn in (("Datei wählen …", self._pick_music), ("Stück aus den Spielen …", self._pick_original),
                         ("Original", self._clear_music), ("▶", self._preview_selected), ("■", self._stop_preview),
                         ("Für alle Spiele übernehmen", self._music_to_all), ("Alles zurücksetzen", self._reset_music)):
            b = QPushButton(text)
            b.clicked.connect(fn)
            btns.addWidget(b)
        self.normalize = self._check("Lautstärke angleichen", self.s["normalize"])
        btns.addWidget(self.normalize)
        btns.addStretch()
        apply_btn = QPushButton("Jetzt einbauen")
        apply_btn.clicked.connect(lambda: self._apply_music_async(self.game))
        btns.addWidget(apply_btn)
        lay.addLayout(btns)
        n = QLabel("Jedes Stück lässt sich durch eine eigene Datei (MP3, FLAC, OGG, WAV …) oder durch ein Originalstück aus Yugi, "
                   "Kaiba oder Joey ersetzen. Eingebaut wird beim Spielstart; die Musik läuft in Schleife. "
                   "Das Original bleibt als Voice.dat.orig erhalten.")
        n.setObjectName("muted")
        n.setWordWrap(True)
        lay.addWidget(n)
        return w

    # ---------- game selection / music list ----------
    def _select_game(self, key):
        self.game = key
        for k, c in self.cards.items():
            c.set_selected(k == key)
        self._fill_music()
        self._update_cmd()

    def _fill_music(self, select=None):
        self.tree.clear()
        assigned = self.s["music"].setdefault(self.game, {})
        try:
            self._tracks = music.tracks(self.game)
        except Exception as e:
            self._tracks = []
            self.status.setText(f"Musikliste nicht lesbar: {e}")
        for _name, fname, label, secs in self._tracks:
            p = assigned.get(fname, "")
            it = QTreeWidgetItem([label, mmss(secs), music.describe(p) if p else "— Original —"])
            it.setData(0, Qt.UserRole, fname)
            self.tree.addTopLevelItem(it)
            if fname == select:
                self.tree.setCurrentItem(it)

    def _selected_track(self):
        it = self.tree.currentItem()
        if not it:
            QMessageBox.information(self, "Musik", "Bitte zuerst ein Stück auswählen.")
            return None
        return it.data(0, Qt.UserRole)

    def _pick_music(self):
        t = self._selected_track()
        if not t:
            return
        filt = ";;".join(f"{name} ({pat})" for name, pat in music.AUDIO_TYPES)
        p, _ = QFileDialog.getOpenFileName(self, "Musik auswählen", "", filt)
        if p:
            self.s["music"][self.game][t] = os.path.normpath(p)
            self._fill_music(t)

    def _pick_original(self):
        """Choose an original piece of any of the three games for the selected track."""
        t = self._selected_track()
        if not t:
            return
        dlg = QDialog(self)
        dlg.setWindowTitle("Stück aus den Spielen wählen")
        dlg.resize(560, 480)
        lay = QVBoxLayout(dlg)
        tree = QTreeWidget()
        tree.setHeaderLabels(["Spiel", "Stück", "Länge"])
        tree.setRootIsDecorated(False)
        tree.setAlternatingRowColors(True)
        tree.setColumnWidth(0, 170)
        tree.setColumnWidth(1, 260)
        for g, name, _fname, label, secs in music.all_tracks():
            it = QTreeWidgetItem([games.GAMES[g]["title"], label, mmss(secs)])
            it.setData(0, Qt.UserRole, music.orig_spec(g, name))
            tree.addTopLevelItem(it)
        lay.addWidget(tree, 1)

        def chosen():
            it = tree.currentItem()
            return it.data(0, Qt.UserRole) if it else None

        def take():
            spec = chosen()
            if spec:
                self._stop_preview()
                self.s["music"][self.game][t] = spec
                self._fill_music(t)
                dlg.accept()

        btns = QHBoxLayout()
        for text, fn in (("▶ Anhören", lambda: chosen() and self._preview(chosen())), ("■ Stopp", self._stop_preview)):
            b = QPushButton(text)
            b.clicked.connect(fn)
            btns.addWidget(b)
        btns.addStretch()
        ok = QPushButton("Übernehmen")
        ok.clicked.connect(take)
        btns.addWidget(ok)
        lay.addLayout(btns)
        tree.itemDoubleClicked.connect(lambda *_: take())
        dlg.finished.connect(lambda *_: self._stop_preview())
        dlg.exec()

    def _preview(self, source):
        """Play a track source (original piece or own file) in the background."""
        self._stop_preview()
        self.status.setText(f"Spiele {music.describe(source)} …")

        def work():
            try:
                wav = music.convert(source, False)
                winsound.PlaySound(wav, winsound.SND_FILENAME | winsound.SND_ASYNC)
            except Exception as e:
                self.bridge.status.emit(f"Anhören nicht möglich: {e}")

        threading.Thread(target=work, daemon=True).start()

    def _preview_selected(self):
        t = self._selected_track()
        if not t:
            return
        src = self.s["music"][self.game].get(t)
        if not src:   # the game's own original
            name = next((n for n, f, _l, _s in self._tracks if f == t), None)
            src = music.orig_spec(self.game, name) if name else None
        if src:
            self._preview(src)

    def _stop_preview(self):
        winsound.PlaySound(None, winsound.SND_PURGE)

    def _clear_music(self):
        t = self._selected_track()
        if t:
            self.s["music"][self.game].pop(t, None)
            self._fill_music(t)

    def _reset_music(self):
        title = games.GAMES[self.game]["title"]
        if QMessageBox.question(self, "Musik", f"Alle eigenen Stücke für {title} entfernen?") == QMessageBox.Yes:
            self.s["music"][self.game] = {}
            self._fill_music()

    def _music_to_all(self):
        """Copy the selected assignment to the same kind of track in the other games."""
        t = self._selected_track()
        if not t:
            return
        p = self.s["music"][self.game].get(t)
        label = music.LABELS.get(t, t)
        n = 0
        for k in games.GAMES:
            if k == self.game:
                continue
            for _n, fname, lab, _s in music.tracks(k):
                if lab == label:
                    if p:
                        self.s["music"][k][fname] = p
                    else:
                        self.s["music"][k].pop(fname, None)
                    n += 1
        self.status.setText(f"„{label}“ in {n} weiteren Spiel(en) gesetzt.")

    # ---------- actions ----------
    def _args(self):
        a = []
        if self.speedy.isChecked():
            a.append("-speedy")
        if self.showfps.isChecked():
            a.append("-fps")
        if self.nosound.isChecked():
            a.append("-nosound")
        lang = LANGUAGES.get(self.language.currentText(), "")
        if lang:
            a.append(lang)
        a += self.extra.text().split()
        return a

    def _update_cmd(self, *_):
        if hasattr(self, "cmd_label"):
            self.cmd_label.setText(" ".join([games.GAMES[self.game]["exe"]] + self._args()))

    def _collect(self):
        renderer = games.RENDERERS[self.renderer.currentText()]
        self.s.update(game=self.game, renderer=renderer, wrapper=renderer != "off", speedy=self.speedy.isChecked(),
                      showfps=self.showfps.isChecked(), nosound=self.nosound.isChecked(), language=self.language.currentText(),
                      extra=self.extra.text(), normalize=self.normalize.isChecked(), hide_launcher=self.hide_cb.isChecked())
        self.s["video"] = dict(mode=MODES[self.mode.currentText()], shader=self.shader.currentText(), aspect="4:3",
                               integer=self.integer.isChecked(), vsync=self.vsync.isChecked(), maxfps=-1,
                               gamepad=self.gamepad.isChecked(),
                               widescreen=games.WIDESCREEN[self.widescreen.currentText()], hd_text=self.hdtext.isChecked(),
                               hide_overlays=self.hideov.isChecked(),
                               table=self.table.isChecked(), table_tilt=self.tilt.value(), table_fov=self.fov.value(),
                               table_board_scale=self.boardscale.value(), table_depth=self.depth.value(),
                               table_hand=self.tablehand.isChecked(), table_hand_scale=self.handscale.value(),
                               table_bg=games.TABLE_BG_NAMES[self.tablebg.currentText()], table_color=self.tablecolor,
                               table_fx=self.tablefx.isChecked(),
                               share_cards=self.sharecards.isChecked(), full_deck=self.fulldeck.isChecked())
        save_settings(self.s)

    def _set_busy(self, busy, text=None):
        self.busy = busy
        self.play_btn.setEnabled(not busy)
        if text:
            self.status.setText(text)

    def _in_background(self, work, then, error_title, error_status):
        """Run work() in a thread; then() and errors back in the GUI thread."""
        def run():
            try:
                work()
                self.bridge.call.emit(lambda: (self._set_busy(False), then and then()))
            except Exception as e:
                msg = str(e)
                self.bridge.call.emit(lambda: (self._set_busy(False, error_status),
                                               QMessageBox.critical(self, error_title, msg)))

        threading.Thread(target=run, daemon=True).start()

    def _music_pending(self, key):
        sig = music.signature(self.s["music"].get(key, {}), self.s["normalize"])
        return self.s["music_applied"].get(key, music.signature({}, self.s["normalize"])) != sig, sig

    def _apply_music_async(self, key, then=None):
        self._collect()
        pending, sig = self._music_pending(key)
        if not pending and then is None:
            self.status.setText("Musik ist bereits eingebaut.")
            return
        if not pending:
            then()
            return
        self._set_busy(True, "Baue Musik ein …")

        def work():
            music.apply(key, self.s["music"].get(key, {}), self.s["normalize"], progress=self.bridge.status.emit)
            self.s["music_applied"][key] = sig
            save_settings(self.s)
            self.bridge.status.emit("Musik eingebaut.")

        self._in_background(work, then, "Musik", "Fehler beim Einbauen der Musik.")

    def _play(self):
        if self.busy:
            return
        # board settings changed in a game since the launcher was opened
        probe = {"video": {k: self.s["video"].get(k) for k in USER_KEYS}}
        if import_ingame(probe):
            for k, w in (("table_tilt", self.tilt), ("table_fov", self.fov), ("table_hand_scale", self.handscale),
                         ("table_board_scale", self.boardscale)):
                w.s.setValue(int(probe["video"][k]))
        self._collect()
        key = self.game
        self._fulldeck_async(key, then=lambda: self._apply_music_async(key, then=lambda: self._launch(key)))

    def _fulldeck_async(self, key, then):
        """Yugi's data.dat with or without Joey's card pictures (Full Deck)."""
        if key != "yugi":
            then()
            return
        enable = self.s["video"].get("full_deck", True) and self.s["renderer"] == "hd" and fulldeck.available()
        self._set_busy(True, "Bereite Yugis Kartensatz vor …")
        self._in_background(lambda: fulldeck.apply(enable, progress=self.bridge.status.emit), then,
                            "Full Deck", "Fehler beim Kartensatz.")

    def _launch(self, key):
        try:
            renderer = self.s["renderer"]
            if renderer == "hd" and not games.hd_available(key):
                renderer = "cnc"
                self.status.setText("HD-Renderer gibt es für dieses Spiel noch nicht – starte klassisch.")
            if renderer != "off":
                games.install_wrapper(key, renderer)
                games.write_video_config(key, self.s["video"])
                if renderer == "hd":
                    # Full Deck only once Yugi's data.dat has Joey's pictures.
                    video = dict(self.s["video"])
                    video["full_deck"] = key == "yugi" and video.get("full_deck", True) and fulldeck.applied()
                    games.write_render_config(key, video)
            elif games.installed(key):
                games.uninstall_wrapper(key)
            try:
                games.backup_saves()
            except OSError:
                pass    # a missing backup must not keep the game from starting
            args = self._args()
            # The HD renderer takes over the game's window; without -win the
            # game may switch to exclusive fullscreen and bypass it.
            if renderer == "hd":
                # Colour depth switches change how the game presents its
                # picture (with -32 the renderer gets no frames at all); the
                # engine composes in 32 bit anyway.
                args = [a for a in args if a not in ("-16", "-24", "-32")]
                if "-win" not in args:
                    args.append("-win")
            self.proc = subprocess.Popen([games.exe_path(key)] + args, cwd=games.GAMES[key]["dir"])
        except Exception as e:
            QMessageBox.critical(self, "Start fehlgeschlagen", str(e))
            return
        self.status.setText(f"{games.GAMES[key]['title']} läuft …")
        if self.s["hide_launcher"]:
            self.hide()
        self._watch = QTimer(self)
        self._watch.timeout.connect(self._check_game)
        self._watch.start(500)

    def _check_game(self):
        if self.proc and self.proc.poll() is None:
            return
        self._watch.stop()
        self.proc = None
        self.show()
        self.raise_()
        self.status.setText("Bereit.")

    def closeEvent(self, e):
        self._stop_preview()
        self._collect()
        super().closeEvent(e)


def main():
    app = QApplication(sys.argv)
    app.setStyleSheet(STYLE)
    icon = cover_path("yugi")
    if icon:
        app.setWindowIcon(QIcon(icon))
    w = Launcher()
    screen = app.primaryScreen().availableGeometry()
    w.resize(min(1100, int(screen.width() * 0.9)), min(860, int(screen.height() * 0.9)))
    w.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
