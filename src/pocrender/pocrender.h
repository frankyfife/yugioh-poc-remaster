// pocrender - HD renderer for Yu-Gi-Oh! Power of Chaos.
//
// The engine composes every frame in software (800x600, 32 bpp) and presents
// it with GDI StretchBlt. We observe its blits, remember which known picture
// ("atom") was placed where ("layer"), and at present time draw the frame
// with Direct3D 11 at the display's resolution: an upscaled copy of the
// original frame as base, and on top of it the HD version of every layer,
// limited to the pixels where the final frame still shows exactly that
// picture (so anything drawn over it, text, effects etc. stay correct).
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdint.h>
#include <string>
#include <vector>

struct ID3D11ShaderResourceView;

void logf(const char* fmt, ...);

// ------------------------------------------------------------ settings
struct Settings {
    bool hd = true;            // use the HD pack
    bool debug = false;        // tint HD pixels
    int filter = 2;            // base upscale: 0 nearest, 1 bilinear, 2 catmull-rom
    bool stretch = false;      // fill the screen instead of 4:3 pillarbox
    int sides = 1;             // widescreen sides: 0 black, 1 extended picture
    bool vsync = true;
    bool systemCursor = false; // Windows cursor instead of the game's hand
    bool hdCursor = true;      // the game's cursor pictures in HD, drawn at the mouse (cursor=hd)
    bool gamepad = true;       // Xbox controller as mouse
    bool hideOverlays = false; // leave out the game's overlays (cut-ins, banners), see HdEntry::overlay
    bool hdText = true;        // re-render GDI text at high resolution
    std::wstring trunkDir;     // folder keeping the games' card trunks ("" = off)
    bool fixSaves = true;      // accept the games' own saved trunk (see trunk.cpp)
    bool fullDeck = false;     // Yugi: all cards of the series (needs Joey's pictures)
    bool table3d = true;       // duel: panel left, board as a 3D plane in the rest of the screen
    int tableTilt = 30;        // ... board tilt in degrees (0 = top view)
    int tableFov = 60;         // ... seen by a camera with this vertical field of view
    int tableBg = 2;           // ... around it: 0 the board blurred, 1 a colour, 2 frosted glass in that colour
    uint32_t tableColor = 0x203040;   // ... that colour, 0xRRGGBB
    bool tableFx = true;       // ... frosted glass: faint mist and golden glints behind it
    bool tableHand = true;     // ... whole hand cards in front of / behind the board
    int tableHandScale = 100;  // ... their size in percent
    int tableBoardScale = 100; // ... the board's size in percent
    int tableDepth = 14;       // ... thickness of the glass board in game pixels (0 = flat)
    std::wstring hdDir;        // folder with index.tsv
    std::vector<long> shots;   // frame numbers to save as BMP (testing)
    // Mouse input played back at given frames (testing): client pixels; button
    // 0 = only move, 1 = left click, 2 = right click.
    struct Step { long frame; int x, y, button; };
    std::vector<Step> script;
};
extern Settings g_set;
extern int g_gameW, g_gameH;   // size of the engine's picture (800x600)
extern wchar_t g_gameDir[MAX_PATH];

// ------------------------------------------------------------ HD pack
struct HdEntry {
    int rot;                   // engine picture = HD picture rotated by rot*90 deg CCW
    std::wstring path;         // absolute path of the RGBA PNG
    bool font = false;         // a font picture (digits, lettering): replaced whole, like text
    // An overlay of the game: character and summon cut-ins (bust_up), the
    // phase banners, the duel start/end banners. Not drawn with hide_overlays.
    bool overlay = false;
};
namespace pack {
bool Load(const std::wstring& dir);
const HdEntry* Find(uint64_t key);
bool HasSize(int w, int h);       // some indexed picture has this size
bool CardShaped(int w, int h);    // could be a rescaled card copy
// Recognises rescaled copies of cards by a colour-grid signature.
const HdEntry* FindCard(const uint8_t* bits, int stride, int w, int h);
// Returns the texture once it is loaded; queues it for loading otherwise.
ID3D11ShaderResourceView* Get(const HdEntry* e);
void Pump();                   // main thread: take over textures loaded by the worker
ID3D11ShaderResourceView* WaitFor(const HdEntry* e, int ms);   // main thread, once per entry
void Prefetch(const wchar_t* pathPart);
void LoadCursors(const std::wstring& dir);
// Hand pixels (1 bit each) of a cursor sprite, or nullptr if `key` is none.
const std::vector<uint8_t>* CursorMask(uint64_t key, int w, int h);
bool CursorSize(int w, int h);
}

namespace trunk {
void Install(const char* engine, const std::wstring& dir, bool fixSaves, bool fullDeck);
void Tick(long frame);
}

namespace pad {
void Start();
void SetWindow(HWND hwnd, float screenPerGamePixel);
}

// ------------------------------------------------------------ atoms/layers
// A picture the engine blits that has an HD counterpart.
struct Atom {
    uint64_t key;
    int w, h;
    const HdEntry* hd;                // HD pack entry, or nullptr for text
    ID3D11ShaderResourceView* snap;   // the original pixels, for verification
    ID3D11ShaderResourceView* hdTex;  // HD picture made at runtime (text)
    int ink[4] = { 0, 0, 0, 0 };      // text: l, t, r, b of the glyph pixels in the picture
};

// One placement of an atom in a surface. Source pixel for destination pixel
// P is (P - d) * scale + s; only pixels inside clip are covered.
struct Layer {
    Atom* atom;
    float dx, dy, sx, sy, scx, scy;
    int clip[4];                      // l, t, r, b in destination pixels
    bool keyed;
    uint32_t keyColor;
    long frame;
};

uint64_t ContentKey(const uint8_t* bits, int stride, int w, int h);

namespace text {
bool Install();                   // records GDI TextOutW into DIBs
// HD picture for a DIB the engine wrote text into, or nullptr.
Atom* AtomFor(const uint8_t* bits, int stride, int w, int h);
// Recorded words found inside a composed surface (x, y = their top left).
struct Found { Atom* atom; int x, y; uint32_t keyColor; };
const std::vector<Found>& FindWords(const uint8_t* bits, int stride, int w, int h);
void Stats(long& built, long& rejected);
}

// ------------------------------------------------------------ 2.5D table
namespace table {
extern float X0;                   // the board's left edge (right of the phase buttons, per game)
const float X1 = 800;
void SetGame(const char* engine);
struct Layout {
    bool active;                    // split/3D view (or on the way there)
    float amount;                   // 0 normal 4:3 view .. 1 split 3D view
    float scale;                    // screen pixels per game pixel (panel)
    float panel[2];                 // top left of the panel on the screen
    float toScreen[9], toBoard[9];  // board unit square <-> screen pixels
    float y0, y1;                   // game rows the unit square covers (the hand strips are cut off)
    float toFront[9];               // screen pixels -> unit square of the board's front face (glass)
    bool front;                     // the front face is shown
    bool strip;                     // the engine's hand strips are left off the board
    // The mouse is on a whole hand card: the game's cursor picture there (hand
    // with a speech bubble "Aktivieren!" / "Setze!!", right click switches)
    // would be hidden under the whole cards, so its HD picture is drawn at the
    // mouse (gpu.cpp, GameCursor).
    bool bubble;
    float handCursor[5];            // engine cursor x, y; screen x, y; screen pixels per engine pixel
    int overlayAge;                 // frames since an overlay in the 3D view began, -1 none (testing)
};
// Board rows the engine's hand strips do not reach, and the region counted
// for pixels no known picture explains (gpu.cpp, coverage).
const float HAND_OPP_END = 74, HAND_OWN_START = 526;
// Once per frame, before drawing: the screen layers, and how many pixels of
// the board (and of a strip across its left edge) no layer explains.
void Update(const std::vector<Layer>& screen, int uncoveredBoard, int uncoveredSeam);
bool IsHandLayer(const Layer& l);         // a hand card (or its frame) of the engine's strips
const Layout& Current();
bool ClientToGame(float& x, float& y);   // false: normal 4:3 mapping applies
bool GameToClient(float& x, float& y);
bool OnMouse(UINT m, WPARAM w, LPARAM l);   // Alt + mouse adjusts the board; true = used
void NoteOverlay(int x, int y, int w, int h);   // a big alpha picture was drawn
// Hand cards of the split view: the engine shows only a strip of each; they
// are drawn whole, the player's in front of the board, the opponent's backs
// behind it (screen pixels, in drawing order).
struct HandCard {
    Atom* atom;
    float dx, dy;                   // engine placement
    int clip[4];                    // engine pixels showing it
    bool opponent;
    float rect[4];                  // on the screen: l, t, r, b
};
const std::vector<HandCard>& Hand();
}

// The cursor picture the engine drew on the screen last (alpha blit, main.cpp).
struct GameCursor {
    const HdEntry* hd;                // its HD picture, or nullptr
    const std::vector<uint8_t>* mask; // its hand pixels, or nullptr
    int x, y, w, h;                   // engine pixels
    long frame;
};
const GameCursor& CurrentGameCursor();
// Where the HD cursor goes now: the mouse in client pixels and the engine
// position the game was last given for it; false if the mouse is outside.
bool CursorAnchor(float& mx, float& my, float& gx, float& gy);

// ------------------------------------------------------------ GPU
namespace gpu {
bool Init();
ID3D11ShaderResourceView* CreateSnapshot(const uint8_t* bits, int stride, int w, int h);
ID3D11ShaderResourceView* CreateTexture(const uint8_t* rgba, int w, int h);  // with mips, any thread
bool AttachWindow(HWND hwnd);
void Present(const uint8_t* frame, int stride, const std::vector<Layer>& layers, long frameNo);
// Viewport of the 800x600 picture inside the client area.
void Viewport(float& x, float& y, float& w, float& h);
void ClientSize(float& w, float& h);
}
