# Yu-Gi-Oh! Power of Chaos – Remaster

Ein Fan-Remaster für die PC-Spiele **Yugi the Destiny**, **Kaiba the Revenge** und **Joey the Passion**: ein eigener Direct3D-11-Renderer als `ddraw.dll`-Ersatz (randlos in Monitorauflösung, KI-hochskalierte Grafiken, neu gezeichnete Schriften und Mauszeiger, 3D-Spielbrett, Gamepad) und ein Launcher für alle drei Spiele.

> **Keine Spieldaten enthalten.** Das Repo enthält nur eigenen Code, Skripte und Notizen. Die Spiele, ihre Grafiken und die daraus erzeugten HD-Pakete gehören nicht dazu; du brauchst deine eigenen installierten Originalspiele. Kein Bezug zu Konami.

## Einrichtung aus dem Repo

1. Den Inhalt dieses Repos als Ordner `PoC Remaster` in den Installationsordner von *Yugi the Destiny* legen (die Pfade der drei Spiele stehen in `poc_games.py`).
2. Python 3.12+ und die Pakete installieren: `pip install -r requirements.txt` (oder PySide6 nach `lib\` legen, der Launcher lädt es von dort).
3. [cnc-ddraw 7.1.0.0](https://github.com/FunkyFr3sh/cnc-ddraw/releases) nach `vendor\cnc-ddraw-7.1.0.0\` entpacken.
4. Den Renderer bauen (Visual Studio 2022 Build Tools, 32 Bit): `set EXTRA_LIBS=d3d11.lib dxgi.lib d3dcompiler.lib windowscodecs.lib xinput.lib`, dann `src\build.cmd pocrender` und `src\pocrender\out\ddraw.dll` nach `bin\pocrender\` kopieren.
5. Die HD-Pakete aus den eigenen Spieldateien erzeugen: [waifu2x-ncnn-vulkan](https://github.com/nihui/waifu2x-ncnn-vulkan) installieren, die Umgebungsvariable `WAIFU2X` auf dessen `.exe` setzen und `python hdpack.py all <yugi|kaiba|joey>` ausführen. Danach `python poc_cursors.py` (Mauszeiger) und `python poc_fonts.py` (Schriftbilder) für die neu gezeichneten Grafiken.
6. `launcher.pyw` starten: Spiel anklicken (Doppelklick startet direkt), dann **Spielen**.

## Was Phase 1 macht

| Funktion | Umsetzung |
|---|---|
| Randloses Vollbild in 4K, kein Wechsel der Bildschirmauflösung | [cnc-ddraw 7.1.0.0](https://github.com/FunkyFr3sh/cnc-ddraw) (`ddraw.dll`, `ddraw.ini`, `Shaders\`) plus die Proxy-`winmm.dll` von cnc-ddraw in jedem Spielordner. Die Spiele laden DirectDraw über den vollen Systempfad, deshalb ist der Proxy nötig. |
| Skalierungsfilter | FSR (Standard), Lanczos, Catmull-Rom, xBRZ, Bilinear, Nearest |
| Seitenverhältnis | Original 4:3, mittig ohne Verzerrung; optional ganzzahlig skaliert |
| Startparameter | `-speedy` (Turbo), `-fps`, `-nosound`, `-L<sprache>`, freie Zusatzparameter |
| Musik | Pro Spiel und Stück frei wählbar: eigene Datei (MP3/FLAC/OGG/WAV …, per ffmpeg in 44,1 kHz/16 Bit umgewandelt) oder ein Originalstück aus Yugi, Kaiba oder Joey („Stück aus den Spielen …“, mit Probehören). Wird in `Voice.dat` eingebaut. Das Original bleibt als `Voice.dat.orig` erhalten. |

Tastenkürzel im Spiel (cnc-ddraw): **Alt+Enter** wechselt zwischen Fenster und Randlos, **Druck** speichert einen Screenshot unter `Screenshots\`.

## HD-Renderer (Phase 2, Standard)

Im Launcher unter *Grafik → Renderer* „HD-Renderer (KI-Grafik, 4K)“ wählen (Standard). Er ersetzt cnc-ddraw durch eine eigene `ddraw.dll` (`bin\pocrender\`, Quelltext in `src\pocrender\`):

- Das Spiel zeichnet weiter wie bisher. Die DLL merkt sich, welches Originalbild wo gezeichnet wird, und gibt das Bild per Direct3D 11 randlos in Monitorauflösung aus. Jedes Bild, für das es eine HD-Fassung gibt, wird dabei durch diese ersetzt. Ersetzt wird nur dort, wo das fertige Bild pixelgenau noch das Original zeigt; darübergezeichnete Texte und Effekte bleiben also korrekt.
- HD-Fassungen: mit waifu2x (CUnet, 4×) hochskalierte Originalgrafiken unter `hd\<spiel>\`, erzeugt mit `python hdpack.py all <spiel>`. Mini- und Handkarten nutzen die HD-Fassung der großen Karte.
- **HD-Texte:** Das Spiel schreibt alle Texte (Kartenbeschreibungen, Namen, ATK/DEF) mit GDI. Die DLL zeichnet diese Textaufrufe mit vierfacher Schriftgröße nach. Zur Absicherung wird jeder Text zusätzlich in Originalgröße nachgezeichnet und pixelgenau mit dem Spiel verglichen. Nur bei exakter Übereinstimmung wird ersetzt.
- Was keine HD-Fassung hat, wird mit dem gewählten Filter hochskaliert.
- **Breitbild:** Das Spielbild bleibt 4:3 und unverzerrt (die Engine rechnet fest in 800×600, mehr Sichtfeld gibt es nicht). Die Ränder links und rechts setzen die aktuelle Szene als gespiegeltes, nach außen unschärfer und dunkler werdendes Bild fort und bewegen sich mit. Alternativ: schwarze Ränder oder gestreckt (verzerrt). Abgeschnitten wird nichts.
- **Mauszeiger:** die Hand des Spiels mit allen Aktionsanzeigen („Aktivieren!“, „Setze!!“ …) neu gezeichnet in HD, direkt an der Maus mit der vollen Bildwiederholrate des Monitors (`cursor=hd`; die frühere Option „Windows-Zeiger“ entfällt).
- **Einblendungen ausblenden** (*Grafik → Einblendungen*, Standard aus, alle drei Spiele, HD-Renderer): Charakter-Auftritte und Cut-ins (`bust_up`), Beschwörungs-Cut-ins, Phasen-Banner und die Duell-Start-/Ende-Banner werden nicht gezeichnet; der Ton läuft weiter, das 3D-Brett schaltet dafür nicht mehr auf 4:3. Dialoge und Phasen-Knöpfe bleiben. Keine Spieldatei wird verändert (der Renderer zeichnet diese Bilder einfach nicht).
- **Gamepad (Xbox/XInput):** linker Stick bewegt den Zeiger (RT schneller, Steuerkreuz fein), A = Linksklick, B = Rechtsklick, LB/RB bzw. rechter Stick = Mausrad, Start = Enter, Back = Esc.
- **Karten & Spielstände** (*Spiel → Karten & Spielstände*, Standard an): Auf dieser Installation konnte keines der Spiele seine gesammelten Karten wieder laden. Der entschlüsselte Spielstand beginnt mit einem Kennzeichen der Installation, und dessen Prüfung schlägt fehl. Jeder Start begann deshalb mit dem Startdeck (Yugi: 41 Karten, 32 verschiedene) und überschrieb den alten Stand. Die DLL überspringt diese Prüfung, und Yugi und Kaiba lesen ihre Karten danach an der richtigen Stelle. Zusätzlich hält sie die Karten jedes Spiels in `shared\<spiel>_trunk.bin`, weil Joey und Kaiba sich eine `system.dat` teilen und sich sonst gegenseitig überschreiben. Nach dem Laden wird dieser Stand wiederhergestellt, und Karten der anderen Spiele kommen dazu (pro Karte die höhere Anzahl): Yugi und Kaiba tauschen untereinander (beide enthalten dieselben 466 Karten), Joey bekommt die Karten beider Spiele. Joey-Karten, für die Yugi und Kaiba keine Bilder haben, lassen diese beiden weg. Dadurch ist in Joey „Ganzes Power of Chaos Kartenset“ wählbar. Vor jedem Start sichert der Launcher `system.dat` und die Kartendateien nach `backup\saves\` (die letzten 20 Stände).
- **3D-Spielbrett** (*Grafik → 3D-Spielbrett*, Standard an): Im Duell wird das Bild geteilt. Die Kartenanzeige mit den Phasen-Knöpfen sitzt flach am linken Bildschirmrand, das Spielbrett nutzt die restliche Breite als echte 3D-Fläche: geneigt um *Neigung* (0–70°), gesehen mit dem *Sichtfeld (FOV)* (20–120°). Im Spiel kippt **Alt + Ziehen** das Brett, **Alt + Mausrad** ändert das FOV, **Alt + Umschalt + Mausrad** die Größe der Handkarten, **Alt + Strg + Mausrad** die Größe des Bretts (wird gespeichert und beim nächsten Start übernommen, auch in den Launcher-Reiter *3D-Spielbrett*). Das Brett ist eine Glasplatte mit einstellbarer Tiefe (sichtbare Vorderkante, Lichtkante). Mausklicks werden durch dieselbe Abbildung zurückgerechnet. Die Handkarten zeigt das Spiel nur als schmalen Streifen; im 3D-Modus erscheinen sie ganz (*Ganze Handkarten*): die eigenen in HD vorne am Bildschirmrand (Größe einstellbar) (ein Klick darauf wird an die Stelle weitergegeben, an der das Spiel die Karte erwartet), die Rückseiten des Gegners hinter dem Brett. Die Streifen des Spiels werden dann vom Brett genommen (keine doppelte Reihe). Die Sprechblase des Spiels an der Karte unter dem Mauszeiger (eigentlich ein Mauszeiger-Bild des Spiels) erscheint in HD am Zeiger über den Handkarten: **Rechtsklick** schaltet zwischen „Aktivieren!“ (offen ausspielen) und „Setze!!“ (verdeckt setzen) um, **Linksklick** führt es aus. Rundherum wahlweise Milchglas in einer frei wählbaren Farbe (Standard, optional mit dezentem Nebel und goldenen Lichtpunkten), eine einfarbige Fläche oder das unscharfe Brett. Sobald etwas über die Kante zwischen Kartenanzeige und Brett gezeichnet wird oder ein größerer Teil des Bretts von etwas bedeckt ist, das keinem bekannten Bild entspricht (Duell-Start, Banner, Charakter-Auftritte und Cut-ins, Beschwörungs-Animationen, Dialoge), springt das Bild sofort in die normale 4:3-Ansicht und gleitet danach wieder ins 3D, damit nichts zerteilt wird.
- **Yugi: Full Deck** (*Spiel → Yugi: Full Deck*, Standard an): Yugi the Destiny bekommt alle 771 Karten der Serie, wie „Ganzes Power of Chaos Kartenset“ in Joey. Yugis Kartendaten (Werte, Namen, Regeln) enthalten bereits alle Karten; es fehlen nur die Bilder. Der Launcher übernimmt Joeys 302 fehlende Kartenbilder, die Bildlisten und die Kartentexte in Yugis `data.dat` (Original bleibt als `data.dat.orig`) und in den entpackten Ordner `Version2\data\` (Originale in `backup\yugi_data\`), der Vorrang vor `data.dat` hat. Die DLL setzt Yugis Kartenmasken von „nur Yugi“ auf „alle drei Spiele“, dadurch gibt es Joeys und Kaibas Karten auch als Belohnung nach Duellen. Braucht eine Installation von Joey the Passion. Einschränkung: Yugis Programm kennt 302 der 305 neuen Karten (Effekttabelle bzw. Regelcode; 69 davon sind normale Monster ohne Effekt). Rotmond-Baby hat in Yugi keine Effektlogik; bei Geisteraustreibung, Dunkle Tür, Schild und Schwert, Mystische Box und Bohrkäfer fehlen in Yugi Prüfungen, die Joey hat – diese können unvollständig wirken (nicht im Duell getestet; Liste aller neuen Karten: `re/fulldeck_new_cards.tsv`).
- Der Launcher startet das Spiel dabei immer mit `-win`. Den Fenstermodus übernimmt die DLL und macht daraus randloses Vollbild.

## Bekannte Grenzen

- **Bildrate:** Die Spiellogik läuft fest mit 30 Ticks pro Sekunde. `-speedy` verdoppelt die Ticks, das ganze Spiel läuft dann aber doppelt so schnell (Intro und Animationen gemessen). Für 60 Bilder/s bei normaler Geschwindigkeit: Mit dem HD-Renderer (Direct3D 11) funktioniert die Treiber-Frame-Generation von NVIDIA („Smooth Motion“, NVIDIA App → Grafik → Programmeinstellungen → `joey_pc.exe` usw.).
- **Vollbild im Spielmenü:** Mit dem HD-Renderer im Optionsmenü des Spiels „FENSTER“ eingestellt lassen. „VOLLBILD 16/24/32bit“ schaltet auf exklusives DirectDraw-Vollbild um; dann erreicht das Bild den HD-Renderer nicht mehr (nur Fragmente). Randloses 4K-Vollbild macht der HD-Renderer selbst. Aus demselben Grund entfernt der Launcher `-16`/`-24`/`-32` beim HD-Renderer.

## Dateien

- `launcher.pyw`: Oberfläche (Python/Qt; PySide6 aus `lib\` oder der Python-Installation, Fehler beim Start landen in `launcher_error.log`)
- `src\pocrender\`: der HD-Renderer (C++/Direct3D 11); `src\ddtrace\` und `src\ddprobe\`: Analyse-DLLs aus der Entwicklung
- `hdpack.py`: HD-Pakete aus den Spielarchiven erzeugen (waifu2x)
- `poc_cursors.py`, `poc_fonts.py`: Mauszeiger und Schriftbilder als Vektorgrafik neu zeichnen (Vorlage der Hand: `assets\cursor_ref\`)
- `poc_fulldeck.py`: Yugi: Full Deck
- `re\NOTES.md`: Notizen zur Engine (Adressen, Formate, Renderer-Aufbau)
- `poc_games.py`: Spielpfade, Installation und Konfiguration von cnc-ddraw
- `poc_music.py`: Musikumwandlung und Neubau von `Voice.dat`
- `pocarc.py`: Lesen und Schreiben der KCEJYUGI-Archive (`data.dat`/`Voice.dat`, inklusive LZSS). Auch direkt nutzbar: `python pocarc.py list|extract <archiv> [zielordner]`
- `settings.json`: Einstellungen des Launchers (wird automatisch angelegt)

## Rückgängig machen

Im Launcher unter *Grafik → Renderer* „Original“ wählen und das Spiel einmal starten. Dabei werden `ddraw.dll`, `ddraw.ini`, `winmm.dll` und `Shaders\` aus dem Spielordner entfernt. Für die Musik *Alles zurücksetzen* wählen und einmal starten: Danach ist wieder die Original-`Voice.dat` aktiv.
