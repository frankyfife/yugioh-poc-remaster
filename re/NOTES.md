# Power of Chaos engine – reverse-engineering notes (joey_pc.exe)

Addresses are absolute VAs in `joey_pc.exe` (image base 0x400000, `.text`
0x401000–0x5DA000 is not encrypted; file offset = VA − 0x400000 there).
SecuROM code lives in `.ksss` (0xA5A000+); game code calls Win32 through
SecuROM-redirected pointers (`DAT_00b27cxx`), so GDI calls rarely show up as
imports in Ghidra.

Tools: `out/joey/decomp.c` (whole `.text`, Ghidra 12.1.4), `show.py`
(print/callers/callees/grep), `scripts/ExportAll.java`, `scripts/DecompAt.java`.
Runtime probe: `src/ddprobe` (ddraw.dll stand-in, logs to `ddprobe.log`).

## Rendering model

- Pure software renderer, 800×600, 32-bit pixels (`fmt 7`).
- DirectDraw is only created via COM (`CoCreateInstance(CLSID_DirectDraw)`)
  for fullscreen; frames reach the window with GDI `StretchBlt` from an
  800×600×32 DIB section.
- **`0x4adc10` – `Surface::Blt` (__thiscall, ecx = destination)**
  `(Surface* src, int x, int y, RECT* srcRect /*nullable*/, p5, p6)`.
  Dispatches on source/destination pixel format (`+0x74`) to copy loops
  (e.g. 32→32 in `0x4ad530`). In a duel frame the screen surface
  (`0x1AE580` in this run) receives ~30 of these: background, side panel,
  field cards (50 px minis), hand cards (100 px), LP etc.
  Full signature: `(Surface* src, int x, int y, RECT* srcRect, SIZE* stretchTo,
  RECT* clip)`; `0x547160` does the clipping/stretch setup (stretch when
  `stretchTo` is set). Opaque copy.
- **`0x4b19b0` – colour-keyed blit**, same signature as `Surface::Blt`; the key
  comes from `src->vtbl[0x74/4]()` (= pixel (0,0) of the picture). Writes via
  `0x4c5e90` (32 bpp). Text, icons, card frames, phase markers use it.
- `0x41aeb0` – sprite draw dispatcher: alpha > 0xfe → `vtbl+0x4c`, else
  alpha blend via `vtbl+0x20`. `0x419210` draws one field card (rotation via
  `0x422dd0` / `0x4228f0`, sine table `0xa52ee8`).
- A demo duel frame is ~55 calls, all `Blt` or keyed, all axis-aligned 1:1
  into the screen surface. Layering of full-screen buffers (title, fades)
  also goes through `Blt` (copy32 is called from inside it, `0x4b017b`).
- The screen surface's bits are the DIB that is presented; its rows are
  stored top row first (StretchBlt flips the bottom-up DIB).

### What is drawn (matched by content against data.dat)
- Exact copies of files: field backgrounds, phase/LP graphics, fonts,
  icons, `mini/*.bmp` (50×72), `card/*.bmp` (200×290 in the side panel).
- Opponent minis are the mini rotated 180°; defence position = 90°.
- Hand cards (100×145) are made at runtime from the 200×290 card with an
  unknown filter (not bit-exact to any standard resampler) – recognised by a
  20×29 colour-grid signature (best match ≈ 3, next ≥ 12).
- Not from files: the 230×600 side panel composite, GDI text pictures.

### Surface (blit object)
`+0x10` pixel pointer, `+0x14` stride (bytes), `+0x74` pixel format
(7 = 32 bpp), `+0x0c` start of descriptor passed to copy loops
(`desc+4` = bits, `desc+8` = stride).

### CImage (loaded picture)
`0x496af0` `CImage::Load(name, …)` (virtual, __thiscall): `.yga` → `0x4971b0`
(YGA decode), else BMP path; pixels are converted to 32 bpp.
`0x496970` `CImage::Create(w, h)`; `+0x08` pixels, `+0x0c..+0x18` rect,
`+0x20` row table, `+0x28` stride, `+0x50` colour key = pixel (0,0) & 0xFFFFFF
(BMPs; alpha byte cleared by `0x497160`), `+0x58` “is DIB” (text images use
GDI DIB sections), `+0x5c` HBITMAP, `+0x60` HDC.

## Data
- Archives: `0x5432d0` reads a file from `data.dat` (LZSS `0x54a060`),
  `0x5431b0` opens with search-path fallback, names nibble-swapped
  (`0x4a5d40`).
- Scenes are described by `.txt` lists (e.g. `duel/field/field.txt`,
  `duel/life/lifepoint.txt` with packed coordinates `XXXYYYYYY`).

## HD renderer (src/pocrender)
Observes both blits, keeps per-surface layer lists (picture with an HD
version + placement), propagates them through composite surfaces, and at
`StretchBlt` draws with D3D11: Catmull-Rom upscaled frame, then every layer
in HD, but only on pixels where the final frame still equals the picture's
original pixel (verification against a snapshot texture). HD pack built by
`hdpack.py` (waifu2x CUnet 4×, key = hash of the 32-bit pixels, see
`content_key`).

Output path: base + layers render into a scene texture (4:3, whole pixels,
mip-mapped); `PSComposite` puts it 1:1 into the back buffer and fills the
widescreen sides with a mirrored, mip-blurred, darkened continuation
(`sides=1`) or black (`sides=0`); `stretch=1` makes the scene full screen.

## Text
All text is GDI `TextOutW` (fonts via `CreateFontA`) into short-lived DIB
sections created through `CImage::Create` (caller `0x4969e7`). The DIBs are
top-down in memory although `DIBSECTION.dsBmih.biHeight` is positive.
Descriptions are written one word per DIB; the words reach the description
surface (171×133 Joey) on a path that is neither `Blt` nor a surface vtable
method, so pocrender finds them by exact pixel search (`text::FindWords`).
Single-run labels (ATK/DEF, names) are copied 1:1 into a surface and match by
content key.
Fonts (Yugi, logged 2026-11-05): descriptions/names Arial lfHeight=14 (cell
height), weight 400/700, NONANTIALIASED_QUALITY; ATK/DEF line MS Sans Serif 13,
weight 300. At this size GDI hints the advances very unevenly ("w" 10 px, "i"
2 px): placing HD glyphs by those advances left gaps ("w ird") and shifted thin
letters off their pixels, so the text shader lost them ("stil er"). Now the HD
glyphs use the HD font's own spacing stretched to the original width, each
glyph's ink centre clamped to within 1 original pixel of the original glyph's
(GGO_METRICS at both sizes). Word layers are clipped to their ink box +-1/2 px,
because the word pictures' margins overlap the neighbouring words, which the
text shader would otherwise paint over. debug=1 dumps the first 40 HD text
pictures as `text_atomNN_{1x,hd}.bmp` with their LOGFONT in the log.
Glyph layers (2026-11-05): runtime text and every pack picture whose path
contains `font` (or `lp_123`) are replaced whole instead of pixel by pixel:
`PSGlyph` marks their glyph pixels that are on screen (game resolution) before
the base pass, `PxBase` fills those pixels from the surrounding non-glyph
pixels (no old glyph in the upscaled frame), the cover mask lets the pictures
below paint their HD up to 2 px around the glyphs, and `PSLayer` draws the new
lettering with its own alpha near the glyphs while all glyph pixels nearby are
unchanged on screen. All font pictures are redrawn by `poc_fonts.py`
with one consistent typeface per picture: measured digit height/baseline,
outline width (erosion rings of outline colour), slant (edge slopes; damage,
chain and DEMO get a light italic), outline/fill colours (gradient for
damage/chain/coloured duel digits, halo plate for list/page_font); the font is
the installed typeface whose glyph shapes match the original best (soft IoU),
each glyph centred on the original glyph. Downsampling is a numpy area mean of
premultiplied colour (PIL's RGBA resize premultiplies again and tinted the
edges). Originals in `backup/hd_fonts_orig/`. Calling the original `TextOutW` through the retargeted
gdi32 stub slot recursed (stack overflow); the hook draws with `ExtTextOutW`.

## Shared save (system.dat) and "Ganzes Power of Chaos Kartenset"
Registry `HKLM\SOFTWARE\WOW6432Node\KONAMI\Yu-Gi-Oh! Power Of Chaos\system`:
`InstallDirJ`, `InstallDirK` (Joey/Kaiba), Yugi uses plain `InstallDir`;
`CommonDir` (here only in the HKCU VirtualStore). Yugi (`0x40c280`): reads
CommonDir, else InstallDir, else its own folder; takes the parent and appends
`Yu-Gi-Oh! Power of Chaos Common`. On this machine Yugi ends up with its own
`...YUGI THE DESTINY\Yu-Gi-Oh! Power of Chaos Common\system.dat` (since
2026-03-14), Joey/Kaiba use `...\Konami\Yu-Gi-Oh! Power of Chaos Common`.
`system.dat` (5062 bytes) is ONE shared state: when Yugi was pointed at the
shared folder it overwrote it with its own content (reverted from backup).
Joey's option "Ganzes Power of Chaos Kartenset" was greyed out because the
trunk never survived a restart (see "Trunk" below); solved.
Backups: `PoC Remaster\backup\`.

Format so far: 5062 bytes; header u32 @0 (checksum/random), bytes 4..7 flags
(shared `01 00 00 00`, Yugi `01 04 ca 01`), u32 @8 (time?), u16 @0x18 =
number of cards in the trunk (shared 40, Yugi 1116); then a bit-packed,
apparently scrambled card stream up to ~0x9d0; 16-byte block at ~0x13c0
identical in both; u16 @5058 = checksum. The option buttons are
`j/title/loadon_this_?.bmp` / `loadon_other_?.bmp` (section "LAN" in
`j/title/title.txt`, かばん = trunk). Joey's code only reads its own
`InstallDirJ` (`0x410f5b`); the other games are not checked via registry.
Common-dir code around `0x410ef0`–`0x411100` is not split into functions by
Ghidra (decompile from the real start).

Ruled out (2026-10-30, with the user's OK and backups, all restored):
- trunk content: with Yugi's 1116-card `system.dat` in the shared folder the
  button stays locked;
- Yugi's registry value `InstallDir` (added in the VirtualStore): no change;
- clicking the button does nothing (truly locked, grey trunk icon on it);
- `flcrc` (`0x45cb50`) is an encrypted per-install token, unrelated.
Joey rewrites the shared `system.dat` on every start (bytes 0..3 and 8..11
change). Next step would be the options-screen code that draws
`loadon_other` (image index from `title.txt`) and its enable condition.

## ModTools resolution profiles / 16:9 (tried 2026-10-30, dropped)
derplayer's ModTools patch the engine's screen size (Joey) and the duel
layout; the repo ships `_Other/1280x768.joey2` (5:3). Width 800 is an
immediate at VA `0x411369`, `0x424c8a`, `0x424cce`, `0x43e54d`, `0x424d65`,
`0x424d9b`; height 600 at `0x411361`, `0x424c85`, `0x424cc9`, `0x43e579`,
`0x424da3`, `0x41e849` (ModTools names two pairs swapped). Patching the
widths to 1066 in memory works: the engine composes and presents 1066×600.
But every screen is 4:3 art: menus/logos use x < 800 only, the duel shows
black on the right plus two crate graphics that are normally off-screen.
Without new 16:9 artwork this is not worth it (user decision) – the renderer
keeps 4:3 with extended sides.

## Yugi / Kaiba
Different builds (2003/2004), same engine design. Pixel format at `+0x80`
instead of `+0x74`; bits/stride/rect as in Joey.

| function            | Joey       | Yugi       | Kaiba      |
|---------------------|------------|------------|------------|
| `Surface::Blt`      | `0x4adc10` | `0x49c4b0` | `0x49eb70` |
| keyed blit          | `0x4b19b0` | `0x49de00` | `0x4a04c0` |
| alpha blit (vt+8c)  | `0x4cb6f0` | `0x4c16e0` | `0x4c3da0` |
| surface vtable      | `0x5da90c` | `0x59ac60` | `0x59dc88` |
| `CImage::Create`    | `0x496970` | `0x478d60` | `0x47b3e0` |

Yugi/Kaiba prologues start with `push esi; push edi; mov e?i,ecx; call rel32`
(relocated by `code_hook::Observe(..., relCallAt = 4)`).

## Cursor
The hand is `cursor/cursor00.yga` / `cursor01.yga` (64×64, alpha, format 12),
drawn with the alpha blit from `0x48007f` (Joey). Action cursors
(`cursor_<lang>_atk.yga` …, 80×80) contain the hand plus a label. With the
Windows cursor option pocrender erases the hand pixels (masks from
`hdpack.py write_cursor_masks`) in those pictures before they are drawn.

## Window mode
Started without `-win` the game may go exclusive fullscreen and bypass the
StretchBlt present; the launcher always passes `-win` with the HD renderer.

## Hooking
- Prologue at `0x4b19b0`: `81 EC 9C 00 00 00`.
- Prologue at `0x496970`: `83 EC 2C 53 55` (5 bytes, relocatable).
- Prologue at `0x4ad530`: `8B 44 24 28 8B 4C 24 24` (stack-relative → use
  `code_hook::Observe`, which keeps the stack untouched).
- Prologue at `0x4adc10`: `81 EC 94 00 00 00`.

## Trunk (card collection) and why progress was lost
The trunk is a 0x1188-byte block (Joey `0xa53cc0`, Yugi `0xa10120`, Kaiba
`0xa13140`): u16 per card from +0x0c (low byte = copies owned, bits 8–13 =
copies in deck/side/fusion deck), magic `0xfba5` at +0x1182, checksum at
+0x1184 (= −sum of the first 0x8c2 u16). Card numbering (`card_id.bin`, 1115
ids) is the same in all games. `card_pack.bin` flags: 1 = Yugi, 2 = Kaiba,
4 = Joey. Yugi and Kaiba both contain the same 475 card pictures, Joey 777.
Joey's "Ganzes Power of Chaos Kartenset" is enabled by `0x5bee30`: some owned
card has pack flags inside `(1<<(game+1))-1` but not Joey's bit.

Loader (Joey `0x4831f0`, Yugi `0x4625b0`, Kaiba `0x464a80`): open, read,
decrypt (`[0x5f301c]` Joey), then an integrity check (`[0x5f32f0]->vt+4`
Joey, `[0x5b27f0]->vt+4` = `0x442d80` Kaiba); `je` to the copy on success at
Joey `0x4832a0` (`74 49`), Yugi `0x462658` (`74 22`), Kaiba `0x464b28`
(`74 22`). Afterwards magic/checksum are checked (Joey `0x5be130`, Kaiba
`0x542310`); on failure a NEW trunk is made (Joey `0x5be1d0`, Kaiba
`0x5423d0`) plus starter cards (Joey `0x5bdcc0`).
- Joey: the integrity check fails on its own file although the decrypted
  trunk is fine -> every start reset to the starter trunk. `je`->`jmp` fixes it.
- Yugi and Kaiba (solved 2026-10-31): the cipher is the same in all three
  games (Joey `0x43a3a0`, Yugi `0x42d9a0`, Kaiba `0x42d600`): 4 check bytes,
  then 9-bit packed values, each byte = v^0x35 mod 0x12b (`0x439fb0`). The
  0x1190 plaintext is an 8-byte token (char + u32 time stamp, compared with
  the decrypted registry value `flcrc`, `0x45cdf0`) followed by the trunk.
  Joey strips the token before the check; Yugi/Kaiba only on success, so
  with the `je` patch alone they copied the trunk 8 bytes off (magic `5559`).
  pocrender observes the copy (Yugi `0x46267c`, Kaiba `0x464b4c`) and moves
  the trunk down 8 bytes when needed. Yugi's original `system.dat` held only
  the starter trunk (41 cards, 32 kinds): it was recreated on every start.
- Cards Yugi/Kaiba can show: `card_pack.bin` flags & 3 (466 ids; table in
  `src/pocrender/cardpack.inc`, from Joey's `card_pack.bin`). Kaiba loading
  Joey's shared trunk drops the rest.
- Joey and Kaiba share one `system.dat` (one trunk); Yugi uses its own.
- Kaiba reloads the trunk again some time after the start (seen once at ~16 s).
pocrender (`trunk.cpp`) therefore keeps `<trunk_dir>\<game>_trunk.bin`: on the
first frame with the magic (and whenever owned copies drop = reload) it
restores that file, adds the cards of the loaded trunk (not in Kaiba) and of
the other games' files (Yugi<->Kaiba, Joey<-both), reseals, and writes the
block back every 300 frames when it changed.

## Yugi Full Deck (2026-10-31)
- Yugi's card tables (`card_id`, `card_intid`, `card_prop`, `card_pass`) are
  identical to Joey's; names exist for 302 of Joey's 305 new cards. Picture
  lists (`card/list_card.txt`, `mini/list_card.txt`) map missing cards to
  `card_ura.bmp`. Rule code: Yugi's card-heavy functions reference about as
  many of Joey's card numbers as Joey's (e.g. Joey `0x599d70` / Yugi
  `0x56b630`); ~27 numbers appear only in Joey's code.
- Per-card effect table in `.data`: records {u32 card number (card_id.bin), 5
  handler pointers}; Yugi `0x5aaa38` (430 entries), Joey `0x5ed0a8` (443).
  Fusion table Yugi `0x5aa890` / Joey `0x5ecf10` (same new fusions). Joey merged
  many handlers into shared ones branching on the number (e.g. burn `0x584df0`),
  hence "Joey-only constants" are mostly refactoring. Real gaps (2026-11-05):
  Red-Moon Baby (0x53c, no logic in Yugi); partial: Spirit Elimination 0x60f,
  The Dark Door 0x602, Shield & Sword 0x3c7, Mystic Box 0x4bd, Drill Bug 0x530.
  Per-card details: `re/fulldeck_new_cards.tsv`.
- Masks: `0x401b50(i)` = `card_pack.bin` flags; `0x53ff00` = own mask
  (`1 << game`, game index `[0x5aed1c]` = 0) used for rewards (`0x4350..`) and
  the collection count `0x45d9a0(&owned, &total)`; `0x53ff20` =
  `(1 << (game+1)) - 1` used for trunk/deck checks (`0x45da00`, deck clean-up
  around decomp line 197800). pocrender patches both to `mov eax,7; ret`.
- Yugi reads loose files from `Version2\data\` before `data.dat` (the
  collection count stayed at Yugi's own 710 flagged cards until the loose
  `card_pack.bin` was replaced). Archive names are sorted (binary search);
  `pocarc.rebuild(..., additions=...)` keeps them sorted.
- Deck editor counters: `y/deck_c/font/font_big.bmp` (110x17, 11 glyphs of
  10 px) is blitted opaque into a 20x17 surface, which is then colour-keyed
  onto the screen. The keyed HD fringe now stays inside the blit rectangle,
  includes diagonals and fades out where the HD picture is near the key
  colour; HD sampling is clamped to the blit's source rectangle (no bleeding
  from neighbouring glyphs).

## Hidden overlays (2026-11-05)
`hide_overlays=1`: pack entries whose HD path contains `/bust_up/`,
`/duel/phase_name/` or `/duel/effect/duel_{start,win,lose,draw}_` are flagged
`HdEntry::overlay`; every observer (Blt, keyed, alpha, the other draw
functions) moves such a blit to x = y = -30000 by rewriting its stack
arguments before the engine runs it, so nothing is drawn and no overlay is
noted. `duel/phase/pha_*` are the phase cartouche animations (kept).
Alpha pictures (.yga) are surfaces of format 12, not 7: they have no atoms, so
HideOverlay looks their content key up directly (Yugi's menu cut-in
background `bust_up/yugi_bu/start_1.yga`, the speed lines). debug=1 logs every
HD picture drawn onto the screen once (`pic <fn> WxH at x,y path`) and big
unknown sources (`pic? ... key composite`).
Board settings changed in the game (Alt + mouse) are written to
`pocrender_user.ini` next to the game; the launcher takes them over (newest
file) when it opens and before each start.
In the 3D view the player's whole hand cards lie in even places by their order
(not at the engine's x: the engine spreads its strip around the card under the
mouse, which put another card under the mouse and made the row jump), centred
where the engine's row was while no card is raised, and end left of the
deck/graveyard counters (`duel_fonts` digits on the near right, position
remembered per duel). A chosen hand card is raised up to 128 px (dy >= 400
counts as hand; it was 480, so a high raised card dropped out of the hand).

## 3D duel board (2026-10-31)
`src/pocrender/table.cpp`: duel = a screen layer with a 570x600 picture
(`*/duel/field/fie_*.bmp`, the field mats, unique size) at (230, 0). Split
view: panel (game x 0..X0) flat at the left screen edge, board (X0..800) as a
plane hinged at its near edge, tilted by `table_tilt` and projected by a
camera at mid height with vertical FOV `table_fov`, fitted into the rest of
the screen. X0 = 248 in Yugi/Kaiba (phase buttons end at 247), 258 in Joey
(phase buttons 221..261, deck at 259). Panel rectangle and board corners are
blended between 4:3 placement and split view; the board is drawn through the
inverse homography (unit square <-> screen) in `PSComposite`; the mouse uses
the same maps (`ClientToGame`/`GameToClient`); Alt + drag/wheel adjust tilt
and FOV (`OnMouse`). Back to 4:3 while something >= 120 px wide is drawn
across X0 (banners are drawn row by row from an 800x600 surface, cut-ins),
a big alpha picture is drawn, or a large non-field picture covers the board;
held for 12 frames. Background: board blurred / colour / frosted glass
(luminance of the blurred scene tinted, optional value-noise mist and rare
golden glints).
Other draw functions of the surface class (vtable +0x30/+0x34/+0x78/+0x7c/
+0x80/+0x84/+0x90/+0x98/+0x9c; scaled, rotated, blended; table `DRAW_FNS` in
main.cpp for all three games, same signature start: src, x, y) are observed
too: a picture >= 20000 px drawn with them onto the screen across X0 or
>= 60000 px over the board switches to 4:3 (Joey's rotated character cut-in;
an 800x600 picture slid in at (0,250)); in-place full frames and the mat
don't. Glints: two layers of hashed cells (38 and 22 per picture height),
radius 7-9 % of a cell, pulse = ((1+sin)/2)^4 at 0.25-0.6 rad/s.
Hand cards: screen layers with a 100x145 card atom, the player's at y 528
(only y 528..600 visible; raised when chosen), the opponent's backs
(`card_ura`) at y -72. In the split view (`table_hand`) the board is fitted
into 6..86 % of the screen height; the player's cards are drawn whole at the
bottom (width = 1.3 x the board's near-edge projection of 100 px, x from the
projection, raise follows 528 - dy), the backs above the far edge
(`PSHand`: rounded corners, soft shadow). Clicks inside a drawn hand card go
to the engine's visible strip of that card (x by the relative position,
clamped to its clip).
With hand cards on, the board's unit square covers only game rows 74..526
(the engine's hand strips are cut off, else the opponent's row showed twice);
`Layout.y0/y1`. Glass plate: `table_depth` game pixels thick; its front face
(near edge projected one depth lower) gets its own inverse homography
(`toFront`) and is shaded in `PSComposite` (background through tinted glass,
blurred near-edge colours, lit upper rim, thin lit lower edge); the board top
gets a 2.5 px lit rim. Sizes: `table_hand_scale` (50-200 %),
`table_board_scale` (50-150 %), also Alt+Shift / Alt+Ctrl + wheel.
Launcher is Qt (PySide6) since 2026-11-01; old tkinter one in
`backup/launcher_tk.pyw`. PySide6_Essentials 6.11.2 is vendored in `lib\`
(the launcher puts it first on sys.path): packages installed from the Claude
app land in its virtualized %APPDATA% and are invisible to a double-click.
pythonw errors go to `launcher_error.log`.

### Overlays, hand strips, speech bubble (2026-11-01)
- Coverage (gpu.cpp `Coverage`): every frame all screen layers are drawn
  with `PSMask` into an R8 800x600 target and read back; pixels no layer
  shows are counted on the board (x >= X0+24, rows 74..526) and in a seam
  strip X0-24..X0+24. >= 45000 (board) or >= 2500 (seam) = overlay, held
  12 frames (Yugi demo: normal play <= 23000 / 1423; Joey's cut-ins
  113000-135000). Catches what the hooks miss (Joey's cut-ins, summon
  animations). On an overlay the view jumps to 4:3 at once (a glide put the
  first frames torn on the board), back to 3D it glides (0.1/frame).
  A popup (4:3 frame over the frozen 3D view) was built and dropped again:
  the user prefers the switch. Overlays cannot be cut out in general: the
  engine blends rotated/scaled/alpha pictures into the one frame.
- Hand strips: in the 3D view (`Layout.strip`) the engine's hand cards
  (100x145 at dy >= 480 or <= -40) and the chosen-card frame
  (`card_waku#l`, 108x153) are not drawn; they go into the keyed cover
  mask, so the mat and field cards below paint their HD pixels there.
- The hand card under the cursor is raised (dy 496) and every channel is
  multiplied by 1.25 (clamped; e.g. 108 -> 135). `FadeShows` accepts that
  for hand layers (`fade` 2) - not the general fades, which the half
  transparent bubble would pass.
- No summon menu in any of the games: hovering a hand card shows a speech
  bubble ("Aktivieren!", "Setze!!"); right click toggles, left click plays.
  No bubble for cards that cannot be played (tributes, opponent's turn).
  The bubble IS THE CURSOR PICTURE: `cursor\cursor_<lang>_act/set/summon/
  setatk/setdef/flip/atk/...` (80x80 YGA, alpha blit, in the HD pack). In
  the 3D view (2026-11-05): `Observe_Alpha` remembers per surface the HD
  entry and hand mask of each cursor picture (keyed before the hand is
  erased) and the one last drawn on the screen (`CurrentGameCursor`); over
  a whole hand card the mouse goes to the bottom left of the card's strip
  (x clip.l+8, y clip.b-4, so the engine's own bubble stays off the board)
  and gpu.cpp draws the HD cursor picture at the mouse with the same offset
  and the card's scale (`PSSprite`, hand left out via the mask with the
  Windows cursor), pushed left at the screen edge. An earlier attempt cut
  the bubble's pixels out of the frame - showed through/ghosted, dropped.
- Glass front face: drawn straight down from the near edge at the near
  edge's scale (true perspective made it vanish: at tilt = fov / 2 the
  camera looks along the face).
- Testing: ini `script = frame:x:y[:m|:r] ...` plays mouse input (client
  pixels; m = move only, r = right click) as window messages plus a fake
  GetCursorPos - no real cursor moves. Joey duel: `600:1920:1224
  760:1920:1224 830:1920:1224 950:1920:1080 1300/1420/1540:1704:1620`
  (janken may tie), EP button in 3D at 868,1782. With `debug=1`: layer
  list and coverage mask (`*_cover.pgm`) at `shots` frames, and shots of
  the first frames of the first 4 overlays in 3D. Scripts in the session
  scratchpad (`tools/jrun.ps1`, `shotrun.ps1`).
Not yet checked: Kaiba (its demo did not start by itself), Alt + drag/wheel,
the bubble in Yugi/Kaiba.

## Review fixes (2026-11-30)
- Glyph layers: PSGlyph marks only glyph pixels the new lettering really
  replaces (`GlyphDraws`, the same 5x5 "intact" test PSLayer uses). Pictures
  below skip glyph pixels (`glyphMask`, t4 in pass b) instead of the fade test,
  which repainted white/black old glyphs from big layers (mat, 800x600).
- Swap chain resize unbinds the back buffer first and checks the HRESULT;
  Present failures (device removed) are logged once.
- text: FindWords drops cached matches whose atoms were retired; DIBs over
  160000 px are not recorded (HD build memory); `g_live` is capped; right/centre
  aligned text is placed from its left end.
- table: hand row centre kept in engine x; counter position follows the
  current frame (held while a card is raised or 90 frames).
- pack: font/overlay flags of shared keys are ANDed; `null`/`dummy`
  placeholders are never overlays.
- main: HideOverlay looks pictures up by content key for formats 7 and 12 with
  a row-signature cache and moves them by -(2(w+h)+256); alpha NoteOverlay only
  for the screen; text paths check readability; ini: `cursor` case-insensitive,
  `table_color` may start with '#', filter/sides clamped; script parser bound.

