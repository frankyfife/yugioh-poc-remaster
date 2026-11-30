// pocrender entry point: hooks, layer tracking, window and input.
#include "pocrender.h"
#include <stdio.h>
#include <stdarg.h>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include "../common/redirect.h"
#include "../common/inline_hook.h"
#include "../common/passthrough.h"
#include "../common/code_hook.h"

Settings g_set;
int g_gameW = 800, g_gameH = 600;
wchar_t g_gameDir[MAX_PATH];

static FILE* g_log;
static CRITICAL_SECTION g_logCs;
static DWORD g_t0;

void logf(const char* fmt, ...)
{
    if (!g_log) return;
    EnterCriticalSection(&g_logCs);
    fprintf(g_log, "[%8.3f] ", (GetTickCount() - g_t0) / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logCs);
}

// ------------------------------------------------------------ engine
// Surface: +0x00 vtable, +0x10 bits, +0x14 stride, +0x18..+0x24 rect
// (left, top, right, bottom), pixel format at +fmtOff (7 = 32 bpp).
// Both blits are __thiscall (ecx = destination) with
// (Surface* src, int x, int y, RECT* srcRect, SIZE* stretchTo, RECT* clip).
// The alpha blit (surface vtable +0x8c) draws pictures with an alpha channel
// (YGA, pixel format 12), e.g. the hand cursor; same signature.
// Each game build is recognised by the prologue bytes at these addresses.
struct EngineAddrs {
    const char* name;
    uint32_t blt, keyed, alpha;
    int proLen, relCallAt;          // relocated prologue bytes, offset of a call in them
    uint8_t bltPro[9], keyedPro[9], alphaPro[9];
    int fmtOff;
};
static const EngineAddrs ENGINES[] = {
    { "joey", 0x4adc10, 0x4b19b0, 0x4cb6f0, 6, -1,
      { 0x81, 0xEC, 0x94, 0x00, 0x00, 0x00 }, { 0x81, 0xEC, 0x9C, 0x00, 0x00, 0x00 }, { 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00 }, 0x74 },
    // push esi; push edi; mov edi,ecx (alpha: mov esi,ecx); call rel32
    { "yugi", 0x49c4b0, 0x49de00, 0x4c16e0, 9, 4,
      { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0x27, 0x6E, 0xFE, 0xFF }, { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0xD7, 0x54, 0xFE, 0xFF },
      { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0xF7, 0x1B, 0xFC, 0xFF }, 0x80 },
    { "kaiba", 0x49eb70, 0x4a04c0, 0x4c3da0, 9, 4,
      { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0x97, 0x6D, 0xFE, 0xFF }, { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0x47, 0x54, 0xFE, 0xFF },
      { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0x67, 0x1B, 0xFC, 0xFF }, 0x80 },
};
static int g_fmtOff = 0x74;
static const uint32_t IMAGE_LO = 0x400000, IMAGE_HI = 0xC30000;

struct Surf {
    const uint8_t* p;
    const uint8_t* bits() const { return *(const uint8_t* const*)(p + 0x10); }
    int stride() const { return *(const int*)(p + 0x14); }
    int left() const { return *(const int*)(p + 0x18); }
    int top() const { return *(const int*)(p + 0x1c); }
    int w() const { return *(const int*)(p + 0x20) - left(); }
    int h() const { return *(const int*)(p + 0x24) - top(); }
    int fmt() const { return *(const int*)(p + g_fmtOff); }
};

static bool Readable(const void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (const uint8_t*)p + n <= (const uint8_t*)mbi.BaseAddress + mbi.RegionSize;
}

// ------------------------------------------------------------ content key
// sum((rgb + 1) * splitmix64(i)) ^ splitmix64(w << 16 | h), alpha ignored.
// Mirrors hdpack.py content_key().
static inline uint64_t SplitMix(uint64_t z)
{
    z += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static std::vector<uint64_t> g_mix;   // splitmix64(i) for the first pixels
static int64_t g_hashedPx;            // statistics

uint64_t ContentKey(const uint8_t* bits, int stride, int w, int h)
{
    if (g_mix.empty()) {
        g_mix.resize(1024 * 1024);
        for (size_t i = 0; i < g_mix.size(); i++) g_mix[i] = SplitMix(i);
    }
    uint64_t s = 0;
    size_t i = 0;
    g_hashedPx += (int64_t)w * h;
    for (int y = 0; y < h; y++) {
        const uint32_t* row = (const uint32_t*)(bits + (size_t)y * stride);
        for (int x = 0; x < w; x++, i++) {
            uint64_t k = i < g_mix.size() ? g_mix[i] : SplitMix(i);
            s += ((row[x] & 0xFFFFFFu) + 1ull) * k;
        }
    }
    return s ^ SplitMix(((uint64_t)w << 16) | (uint64_t)h);
}

// ------------------------------------------------------------ atoms
static std::unordered_map<uint64_t, Atom*> g_atoms;
static std::unordered_map<const void*, std::vector<Layer>> g_layers;   // per destination surface
static long g_frame;

// Content keys of source surfaces (all but tiny ones), reused for a while: hashing a
// 800x600 picture on every blit costs ~1 ms. A stale key is harmless, the
// per-pixel verification simply rejects a picture that no longer matches.
struct KeyCache { const uint8_t* bits; uint64_t key; long frame; };
static std::unordered_map<const void*, KeyCache> g_keyCache;
static const size_t BIG = 32 * 32;
static const long KEY_REUSE_FRAMES = 8;   // a reused surface shows low-res for at most ~0.25 s

// Returns the atom for a source surface, or nullptr if it has no HD version.
static Atom* AtomFor(Surf s)
{
    int w = s.w(), h = s.h(), stride = s.stride();
    if (s.fmt() != 7 || w <= 0 || h <= 0 || w > 4096 || h > 4096 || stride < w * 4) return nullptr;
    // Surfaces the engine composes into are not pictures from the archive.
    if (g_layers.count(s.p)) return nullptr;
    if (!pack::HasSize(w, h) && !pack::CardShaped(w, h)) return nullptr;
    const uint8_t* bits = s.bits() + (size_t)s.top() * stride + s.left() * 4;
    if (!Readable(bits, (size_t)stride * (h - 1) + w * 4)) return nullptr;
    uint64_t key;
    bool big = (size_t)w * h >= BIG;
    auto kc = big ? g_keyCache.find(s.p) : g_keyCache.end();
    if (kc != g_keyCache.end() && kc->second.bits == bits && g_frame - kc->second.frame < KEY_REUSE_FRAMES) {
        key = kc->second.key;
    } else {
        key = ContentKey(bits, stride, w, h);
        if (big) g_keyCache[s.p] = KeyCache{ bits, key, g_frame };
    }
    auto it = g_atoms.find(key);
    if (it != g_atoms.end()) return it->second;
    Atom* a = nullptr;
    const HdEntry* e = pack::Find(key);
    if (!e) e = pack::FindCard(bits, stride, w, h);
    if (e) {
        a = new Atom{ key, w, h, e, gpu::CreateSnapshot(bits, stride, w, h) };
        if (!a->snap) { delete a; a = nullptr; }
    }
    // Remember misses too, except for big pictures: full-screen layers change
    // every frame during transitions and would pile up.
    if (a || (size_t)w * h <= 300 * 300) g_atoms[key] = a;
    return a;
}

// ------------------------------------------------------------ layers per surface
static const void* g_screen;          // the surface that is presented
static const size_t MAX_LAYERS = 2048;

static void Intersect(int* r, const int* o)
{
    r[0] = std::max(r[0], o[0]); r[1] = std::max(r[1], o[1]);
    r[2] = std::min(r[2], o[2]); r[3] = std::min(r[3], o[3]);
}
static bool Empty(const int* r) { return r[0] >= r[2] || r[1] >= r[3]; }
static bool Inside(const int* in, const int* out)
{
    return in[0] >= out[0] && in[1] >= out[1] && in[2] <= out[2] && in[3] <= out[3];
}

// Removes `cut` from rectangle r where the rest stays a rectangle; returns
// true if nothing of r is left.
static bool Subtract(int* r, const int* cut)
{
    if (Inside(r, cut)) return true;
    if (cut[1] <= r[1] && cut[3] >= r[3]) {           // spans the full height
        if (cut[0] <= r[0] && cut[2] > r[0]) r[0] = cut[2];
        else if (cut[2] >= r[2] && cut[0] < r[2]) r[2] = cut[0];
    } else if (cut[0] <= r[0] && cut[2] >= r[2]) {    // spans the full width
        if (cut[1] <= r[1] && cut[3] > r[1]) r[1] = cut[3];
        else if (cut[3] >= r[3] && cut[1] < r[3]) r[3] = cut[1];
    }
    return Empty(r);
}

static void OnBlit(const uint8_t* dstP, const uint8_t* srcP, int x, int y, const RECT* srcRect,
                   const SIZE* stretch, const RECT* clip, bool keyed)
{
    if (!dstP || !srcP || !Readable(dstP, 0x84) || !Readable(srcP, 0x84)) return;
    Surf dst{ dstP }, src{ srcP };
    // Source rectangle in source surface coordinates (relative to its rect).
    int sr[4] = { 0, 0, src.w(), src.h() };
    if (srcRect) {
        if (!Readable(srcRect, sizeof(RECT))) return;
        int r[4] = { srcRect->left, srcRect->top, srcRect->right, srcRect->bottom };
        Intersect(sr, r);
    }
    if (Empty(sr)) return;
    int dw = sr[2] - sr[0], dh = sr[3] - sr[1];
    if (stretch) {
        if (!Readable(stretch, sizeof(SIZE)) || stretch->cx <= 0 || stretch->cy <= 0) return;
        dw = stretch->cx; dh = stretch->cy;
    }
    int vis[4] = { x, y, x + dw, y + dh };
    int bounds[4] = { 0, 0, dst.w(), dst.h() };
    Intersect(vis, bounds);
    if (clip && Readable(clip, sizeof(RECT))) {
        int c[4] = { clip->left, clip->top, clip->right, clip->bottom };
        Intersect(vis, c);
    }
    if (Empty(vis)) return;
    float scx = (float)(sr[2] - sr[0]) / dw, scy = (float)(sr[3] - sr[1]) / dh;
    // Anything drawn across the edge between the detail panel and the board
    // (banners, often row by row from a picture of the whole screen) belongs
    // to the whole 4:3 picture; the field mat and full-screen pictures don't.
    if (dstP == g_screen && vis[0] < table::X0 - 2 && vis[2] > table::X0 + 2 &&
        !(vis[0] == 0 && vis[1] == 0 && vis[2] == dst.w() && vis[3] == dst.h()) &&
        !(x == 230 && y == 0 && src.w() == 570 && src.h() == 600))
        table::NoteOverlay(vis[0], vis[1], vis[2] - vis[0], vis[3] - vis[1]);

    auto& L = g_layers[dstP];
    // An opaque blit hides what it covers: drop covered layers, and trim
    // layers it covers across their full width or height.
    if (!keyed) {
        if (Inside(bounds, vis)) L.clear();
        else L.erase(std::remove_if(L.begin(), L.end(), [&](Layer& l) { return Subtract(l.clip, vis); }), L.end());
    }
    uint32_t key = 0;
    if (keyed) {
        // Colour key of the source picture (engine: pixel (0,0), alpha ignored).
        const uint8_t* b = src.bits() + (size_t)src.top() * src.stride() + src.left() * 4;
        key = Readable(b, 4) ? (*(const uint32_t*)b & 0xFFFFFF) : 0;
    }

    auto it = g_layers.find(srcP);
    bool composite = it != g_layers.end() && !it->second.empty() && !stretch;
    if (composite) {
        // Re-place the layers of the source surface.
        float ox = (float)(x - sr[0]), oy = (float)(y - sr[1]);
        std::vector<Layer> add;
        for (const Layer& l : it->second) {
            Layer n = l;
            Intersect(n.clip, sr);
            n.clip[0] += x - sr[0]; n.clip[2] += x - sr[0];
            n.clip[1] += y - sr[1]; n.clip[3] += y - sr[1];
            Intersect(n.clip, vis);
            if (Empty(n.clip)) continue;
            n.dx += ox; n.dy += oy;
            n.keyed = l.keyed || keyed;
            if (!l.keyed && keyed) n.keyColor = key;
            n.frame = g_frame;
            add.push_back(n);
        }
        L.insert(L.end(), add.begin(), add.end());
    }
    Atom* a = g_set.hd ? AtomFor(src) : nullptr;
    bool textOk = g_set.hdText && src.fmt() == 7 && src.left() == 0 && src.top() == 0 && src.w() > 0 && src.h() > 0 &&
                  src.stride() >= src.w() * 4 && Readable(src.bits(), (size_t)src.stride() * (src.h() - 1) + src.w() * 4);
    if (!a && textOk)
        a = text::AtomFor(src.bits(), src.stride(), src.w(), src.h());
    if (a) {
        Layer n{};
        n.atom = a;
        n.dx = (float)x; n.dy = (float)y;
        n.sx = (float)sr[0]; n.sy = (float)sr[1];
        n.scx = scx; n.scy = scy;
        memcpy(n.clip, vis, sizeof(vis));
        n.keyed = keyed;
        n.keyColor = key;
        n.frame = g_frame;
        L.push_back(n);
    } else if (textOk && !stretch) {
        // Text composed of single words: one HD layer per word found.
        for (const text::Found& f : text::FindWords(src.bits(), src.stride(), src.w(), src.h())) {
            Layer n{};
            n.atom = f.atom;
            n.dx = (float)(x - sr[0] + f.x); n.dy = (float)(y - sr[1] + f.y);
            n.scx = n.scy = 1;
            n.clip[0] = (int)n.dx; n.clip[1] = (int)n.dy;
            n.clip[2] = n.clip[0] + f.atom->w; n.clip[3] = n.clip[1] + f.atom->h;
            // Only around the word's own glyphs (2 pixels, the reach of the
            // new lettering): the word pictures have a margin that reaches
            // into the neighbouring words.
            int ink[4] = { n.clip[0] + f.atom->ink[0] - 2, n.clip[1] + f.atom->ink[1] - 2,
                           n.clip[0] + f.atom->ink[2] + 2, n.clip[1] + f.atom->ink[3] + 2 };
            Intersect(n.clip, ink);
            Intersect(n.clip, vis);
            if (Empty(n.clip)) continue;
            n.keyed = true;            // around the glyphs the surface's own pixels show
            n.keyColor = f.keyColor;
            n.frame = g_frame;
            L.push_back(n);
        }
    }
    if (L.size() > MAX_LAYERS) L.erase(L.begin(), L.begin() + (L.size() - MAX_LAYERS));
}

// Time spent in our hooks, for the per-300-frame log line.
static LARGE_INTEGER g_qpf;
static int64_t g_tBlit, g_tPresent;
static inline int64_t Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

// hide_overlays: a picture of the game's overlays (HdEntry::overlay) is
// drawn far outside every surface (the engine clips it away); the sound of
// the scene plays as usual, and the 3D board has no reason to switch.
// debug: every picture with an HD version drawn onto the screen, once (path,
// drawing function, place), to find what a scene consists of.
static void LogPic(const uint8_t* srcP, const char* via, int x, int y, uint32_t ecx)
{
    if (!g_set.debug || !g_screen || !srcP || !Readable(srcP, 0x84)) return;
    Atom* a = AtomFor(Surf{ srcP });
    static std::unordered_set<const void*> seen;
    Surf sf{ srcP };
    if (!a && (long)sf.w() * sf.h() >= 60000 && seen.size() < 3000 && seen.insert(srcP).second) {
        uint64_t k = 0;
        int st2 = sf.stride();
        const uint8_t* b = sf.bits();
        const uint8_t* pb = b ? b + (size_t)sf.top() * st2 + sf.left() * 4 : nullptr;
        if (sf.fmt() == 7 && pb && st2 >= sf.w() * 4 && Readable(pb, (size_t)st2 * (sf.h() - 1) + sf.w() * 4))
            k = ContentKey(pb, st2, sf.w(), sf.h());
        logf("pic? %s %dx%d fmt %d at %d,%d to %s key %016llx composite %d", via, sf.w(), sf.h(), sf.fmt(), x, y,
             (const void*)ecx == g_screen ? "screen" : "other", (unsigned long long)k, (int)g_layers.count(srcP));
        return;
    }
    if ((const void*)ecx != g_screen) return;
    if (!a || !a->hd || seen.size() > 3000 || !seen.insert(a).second) return;
    logf("pic %s %dx%d at %d,%d %ls", via, a->w, a->h, x, y, a->hd->path.c_str());
}

// A cheap check that a surface still holds what was looked up: three of
// its rows (top, middle, bottom).
static uint64_t RowSig(const uint8_t* bits, int stride, int w, int h)
{
    uint64_t s = 1469598103934665603ull;
    for (int y : { 0, h / 2, h - 1 }) {
        const uint32_t* r = (const uint32_t*)(bits + (size_t)y * stride);
        for (int x = 0; x < w; x++) s = (s ^ (r[x] & 0xFFFFFF)) * 1099511628211ull;
    }
    return s;
}

static bool HideOverlay(uint32_t* st)
{
    if (!g_set.hideOverlays || !g_set.hd) return false;
    const uint8_t* p = (const uint8_t*)st[1];
    if (!p || !Readable(p, 0x84)) return false;
    Surf sf{ p };
    // 32-bit pictures: format 7, alpha pictures (.yga) format 12
    int w = sf.w(), h = sf.h(), stride = sf.stride();
    if ((sf.fmt() != 7 && sf.fmt() != 12) || w <= 0 || h <= 0 || w > 4096 || h > 4096 || stride < w * 4 || !pack::HasSize(w, h))
        return false;
    const uint8_t* bits = sf.bits();
    if (!bits) return false;
    bits += (size_t)sf.top() * stride + sf.left() * 4;
    if (!Readable(bits, (size_t)stride * (h - 1) + w * 4)) return false;
    // looked up once per picture and content (a surface can be reused)
    struct Seen { const uint8_t* bits; uint64_t sig; const HdEntry* e; };
    static std::unordered_map<const void*, Seen> seen;
    uint64_t sig = RowSig(bits, stride, w, h);
    const HdEntry* e;
    auto it = seen.find(p);
    if (it != seen.end() && it->second.bits == bits && it->second.sig == sig) e = it->second.e;
    else {
        e = pack::Find(ContentKey(bits, stride, w, h));
        if (seen.size() > 4096) seen.clear();
        seen[p] = Seen{ bits, sig, e };
    }
    if (!e || !e->overlay) return false;
    // Far enough outside every surface for any rotation or zoom of the
    // picture, small enough for fixed-point position arithmetic.
    int off = -(2 * (w + h) + 256);
    st[2] = (uint32_t)off;
    st[3] = (uint32_t)off;
    return true;
}

static void __cdecl Observe_Blt(uint32_t* st, uint32_t ecx)
{
    LogPic((const uint8_t*)st[1], "blt", (int)st[2], (int)st[3], ecx);
    if (HideOverlay(st)) return;
    int64_t t = Now();
    OnBlit((const uint8_t*)ecx, (const uint8_t*)st[1], (int)st[2], (int)st[3], (const RECT*)st[4],
           (const SIZE*)st[5], (const RECT*)st[6], false);
    g_tBlit += Now() - t;
}

static void __cdecl Observe_Keyed(uint32_t* st, uint32_t ecx)
{
    LogPic((const uint8_t*)st[1], "keyed", (int)st[2], (int)st[3], ecx);
    if (HideOverlay(st)) return;
    int64_t t = Now();
    OnBlit((const uint8_t*)ecx, (const uint8_t*)st[1], (int)st[2], (int)st[3], (const RECT*)st[4],
           (const SIZE*)st[5], (const RECT*)st[6], true);
    g_tBlit += Now() - t;
}

// Alpha blit. The cursor pictures (hand, with a speech bubble on hand cards)
// are remembered with their HD picture, for drawing them whole over the 3D
// view's hand cards (gpu.cpp). With the Windows cursor, the hand is erased
// from them right before the engine draws them (alpha and colour set to 0,
// which is invisible whether the engine blends straight or premultiplied);
// once erased, the picture's key changes, so that runs once each.
struct CursorPic { const HdEntry* hd; const std::vector<uint8_t>* mask; uint64_t key; };
static std::unordered_map<const uint8_t*, CursorPic> g_cursorPics;   // by surface
static GameCursor g_gameCursor;
const GameCursor& CurrentGameCursor() { return g_gameCursor; }

static void __cdecl Observe_Alpha(uint32_t* st, uint32_t ecx)
{
    LogPic((const uint8_t*)st[1], "alpha", (int)st[2], (int)st[3], ecx);
    if (HideOverlay(st)) return;
    const uint8_t* p = (const uint8_t*)st[1];
    if (!p || !Readable(p, 0x84)) return;
    Surf s{ p };
    int w = s.w(), h = s.h(), stride = s.stride();
    // Cut-ins and other big alpha pictures belong to the whole 4:3 picture.
    if ((const void*)ecx == g_screen && (long)w * h >= 20000 && !pack::CursorSize(w, h)) table::NoteOverlay((int)st[2], (int)st[3], w, h);
    if (!pack::CursorSize(w, h) || stride < w * 4) return;
    uint8_t* bits = (uint8_t*)s.bits() + (size_t)s.top() * stride + s.left() * 4;
    if (!Readable(bits, (size_t)stride * (h - 1) + w * 4)) return;
    uint64_t key = ContentKey(bits, stride, w, h);
    auto it = g_cursorPics.find(p);
    if (it == g_cursorPics.end() || it->second.key != key) {
        CursorPic c{ pack::Find(key), pack::CursorMask(key, w, h), key };
        if (g_set.hd && g_set.hdCursor && c.hd) {
            // drawn in HD at the mouse instead (gpu.cpp): the engine draws nothing
            for (int y = 0; y < h; y++) memset(bits + (size_t)y * stride, 0, (size_t)w * 4);
            c.key = ContentKey(bits, stride, w, h);
        } else if (g_set.systemCursor && c.mask) {
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    int i = y * w + x;
                    if ((*c.mask)[i >> 3] & (1 << (i & 7))) *(uint32_t*)(bits + (size_t)y * stride + x * 4) = 0;
                }
            c.key = ContentKey(bits, stride, w, h);
        }
        if (g_set.debug) logf("cursor picture %dx%d %ls", w, h, c.hd ? c.hd->path.c_str() : L"(no HD)");
        it = g_cursorPics.insert_or_assign(p, c).first;
    }
    if ((const void*)ecx == g_screen)
        g_gameCursor = GameCursor{ it->second.hd, it->second.mask, (int)st[2], (int)st[3], w, h, g_frame };
}

// ------------------------------------------------------------ other draw functions
// The surface class has more drawing functions (scaled, rotated, blended);
// pocrender has no HD layers for them, but big pictures drawn with them onto
// the screen (character cut-ins) belong to the whole 4:3 picture (table.cpp).
struct DrawFn { int slot; uint32_t addr; int len, relCallAt; uint8_t pro[9]; };
struct DrawFns { const char* engine; DrawFn fn[9]; };
static const DrawFns DRAW_FNS[] = {
    { "joey", {
        { 0x30, 0x4cc380, 8, -1, { 0x83, 0xEC, 0x5C, 0x53, 0x8B, 0x5C, 0x24, 0x64 } },
        { 0x34, 0x4cc970, 5, -1, { 0x83, 0xEC, 0x14, 0x53, 0x55 } },
        { 0x78, 0x4c84b0, 6, -1, { 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00 } },
        { 0x7c, 0x4c77e0, 6, -1, { 0x81, 0xEC, 0x94, 0x00, 0x00, 0x00 } },
        { 0x80, 0x4ca520, 6, -1, { 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00 } },
        { 0x84, 0x4c94f0, 6, -1, { 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00 } },
        { 0x90, 0x4cbdd0, 6, -1, { 0x81, 0xEC, 0x94, 0x00, 0x00, 0x00 } },
        { 0x98, 0x4cccf0, 6, -1, { 0x81, 0xEC, 0x90, 0x07, 0x00, 0x00 } },
        { 0x9c, 0x4ef820, 6, -1, { 0x81, 0xEC, 0x9C, 0x00, 0x00, 0x00 } } } },
    { "yugi", {
        { 0x30, 0x49fee0, 6, -1, { 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C } },
        { 0x34, 0x4b24e0, 8, 3, { 0x56, 0x8B, 0xF1, 0xE8, 0xF8, 0x0D, 0xFD, 0xFF } },
        { 0x78, 0x4c0470, 5, -1, { 0x83, 0xEC, 0x08, 0x56, 0x57 } },
        { 0x7c, 0x4bff70, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0x67, 0x33, 0xFC, 0xFF } },
        { 0x80, 0x4c0fc0, 5, -1, { 0x83, 0xEC, 0x24, 0x53, 0x56 } },
        { 0x84, 0x4c0a60, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0x77, 0x28, 0xFC, 0xFF } },
        { 0x90, 0x4c1a30, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0xA7, 0x18, 0xFC, 0xFF } },
        { 0x98, 0x4b26f0, 6, -1, { 0x81, 0xEC, 0x04, 0x08, 0x00, 0x00 } },
        { 0x9c, 0x4f2c60, 9, 4, { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0x77, 0x06, 0xF9, 0xFF } } } },
    { "kaiba", {
        { 0x30, 0x4a25a0, 6, -1, { 0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C } },
        { 0x34, 0x4b4ba0, 8, 3, { 0x56, 0x8B, 0xF1, 0xE8, 0x68, 0x0D, 0xFD, 0xFF } },
        { 0x78, 0x4c2b30, 5, -1, { 0x83, 0xEC, 0x08, 0x56, 0x57 } },
        { 0x7c, 0x4c2630, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0xD7, 0x32, 0xFC, 0xFF } },
        { 0x80, 0x4c3680, 5, -1, { 0x83, 0xEC, 0x24, 0x53, 0x56 } },
        { 0x84, 0x4c3120, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0xE7, 0x27, 0xFC, 0xFF } },
        { 0x90, 0x4c40f0, 9, 4, { 0x56, 0x57, 0x8B, 0xF1, 0xE8, 0x17, 0x18, 0xFC, 0xFF } },
        { 0x98, 0x4b4db0, 6, -1, { 0x81, 0xEC, 0x04, 0x08, 0x00, 0x00 } },
        { 0x9c, 0x4f5320, 9, 4, { 0x56, 0x57, 0x8B, 0xF9, 0xE8, 0xE7, 0x05, 0xF9, 0xFF } } } },
};

static void OtherDraw(int slot, uint32_t* st, uint32_t ecx)
{
    LogPic((const uint8_t*)st[1], "other", (int)st[2], (int)st[3], ecx);
    if (HideOverlay(st)) return;
    if (!g_screen || (const void*)ecx != g_screen) return;
    const uint8_t* p = (const uint8_t*)st[1];
    if (!p || !Readable(p, 0x84)) return;
    Surf s{ p };
    int w = s.w(), h = s.h(), x = (int)st[2], y = (int)st[3];
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return;
    if (g_set.debug) {
        static std::vector<uint64_t> seen;
        uint64_t k = ((uint64_t)slot << 48) | ((uint64_t)w << 32) | ((uint64_t)h << 16);
        if (std::find(seen.begin(), seen.end(), k) == seen.end() && seen.size() < 100) {
            seen.push_back(k);
            logf("draw fn +%02x: %dx%d at %d,%d", slot, w, h, x, y);
        }
    }
    // Full-screen pictures in place are whole frames, the mat is the board.
    if ((long)w * h < 20000 || (w == g_gameW && h == g_gameH && x == 0 && y == 0) || (w == 570 && h == 600)) return;
    bool plausible = x > -2048 && x < 2048 && y > -2048 && y < 2048;
    if (plausible && x + w <= table::X0 + 2) return;   // in the detail panel
    table::NoteOverlay(plausible ? x : 0, plausible ? y : 0, plausible ? w : g_gameW, h);
}

template <int I> static void __cdecl Observe_Other(uint32_t* st, uint32_t ecx);
static int g_otherSlot[9];
template <int I> static void __cdecl Observe_Other(uint32_t* st, uint32_t ecx) { OtherDraw(g_otherSlot[I], st, ecx); }
static code_hook::ObserverFn const OTHER_OBS[9] = { Observe_Other<0>, Observe_Other<1>, Observe_Other<2>, Observe_Other<3>,
                                                    Observe_Other<4>, Observe_Other<5>, Observe_Other<6>, Observe_Other<7>,
                                                    Observe_Other<8> };

static int InstallOtherDraws(const char* engine)
{
    int n = 0;
    for (const DrawFns& d : DRAW_FNS) {
        if (strcmp(d.engine, engine)) continue;
        for (int i = 0; i < 9; i++) {
            const DrawFn& f = d.fn[i];
            g_otherSlot[i] = f.slot;
            n += code_hook::Observe(f.addr, OTHER_OBS[i], f.pro, f.len, f.relCallAt);
        }
    }
    return n;
}

// ------------------------------------------------------------ window + input
static HWND g_hwnd;
static WNDPROC g_origProc;
static RECT g_monitor;

// Client pixel -> engine pixel.
static POINT ToGame(int x, int y)
{
    float vx, vy, vw, vh;
    gpu::Viewport(vx, vy, vw, vh);
    float gx = (float)x, gy = (float)y;
    if (!table::ClientToGame(gx, gy)) { gx = (x - vx) * g_gameW / vw; gy = (y - vy) * g_gameH / vh; }
    POINT p;
    p.x = (LONG)std::clamp(gx, 0.0f, g_gameW - 1.0f);
    p.y = (LONG)std::clamp(gy, 0.0f, g_gameH - 1.0f);
    return p;
}

static POINT FromGame(int x, int y)
{
    float vx, vy, vw, vh;
    gpu::Viewport(vx, vy, vw, vh);
    float gx = x + 0.5f, gy = y + 0.5f;
    if (table::GameToClient(gx, gy)) return POINT{ (LONG)gx, (LONG)gy };
    return POINT{ (LONG)(vx + gx * vw / g_gameW), (LONG)(vy + gy * vh / g_gameH) };
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST && table::OnMouse(m, w, l)) return 0;
    if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST && m != WM_MOUSEWHEEL && m != WM_MOUSEHWHEEL) {
        POINT p = ToGame((short)LOWORD(l), (short)HIWORD(l));
        l = MAKELPARAM(p.x, p.y);
    } else if (m == WM_WINDOWPOSCHANGING) {
        // Keep the borderless fullscreen placement.
        WINDOWPOS* wp = (WINDOWPOS*)l;
        wp->x = g_monitor.left; wp->y = g_monitor.top;
        wp->cx = g_monitor.right - g_monitor.left; wp->cy = g_monitor.bottom - g_monitor.top;
        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
    } else if (m == WM_ERASEBKGND) {
        return 1;
    } else if (m == WM_SETCURSOR && (g_set.systemCursor || g_set.hdCursor) && LOWORD(l) == HTCLIENT) {
        SetCursor(g_set.systemCursor ? LoadCursorA(nullptr, IDC_ARROW) : nullptr);   // hd: drawn by gpu.cpp
        return TRUE;
    }
    return CallWindowProcW(g_origProc, h, m, w, l);
}

static void TakeOverWindow(HWND hwnd)
{
    g_hwnd = hwnd;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    g_monitor = mi.rcMonitor;
    g_origProc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)WndProc);
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME);
    SetWindowLongW(hwnd, GWL_STYLE, style | WS_POPUP);
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    SetWindowLongW(hwnd, GWL_EXSTYLE, ex & ~(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME));
    SetWindowPos(hwnd, HWND_TOP, g_monitor.left, g_monitor.top, g_monitor.right - g_monitor.left,
                 g_monitor.bottom - g_monitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    logf("window %p -> borderless %ldx%ld", hwnd, g_monitor.right - g_monitor.left, g_monitor.bottom - g_monitor.top);
    if (!gpu::AttachWindow(hwnd)) logf("swap chain FAILED");
    if (g_set.systemCursor) {
        for (int i = 0; i < 16 && ShowCursor(TRUE) < 0; i++) {}
        SetCursor(LoadCursorA(nullptr, IDC_ARROW));
    }
    float vx, vy, vw, vh;
    gpu::Viewport(vx, vy, vw, vh);
    pad::SetWindow(hwnd, vw / g_gameW);
}

static bool FromGameCode(void* ret) { return (uintptr_t)ret >= IMAGE_LO && (uintptr_t)ret < IMAGE_HI; }

// Test input (ini `script`): the game sees a cursor at the scripted client
// point instead of the real one, and gets the clicks as window messages.
static bool g_scripted;
static POINT g_scriptPos;
static void PlayScript()
{
    if (!g_hwnd) return;
    for (const Settings::Step& s : g_set.script) {
        LPARAM at = MAKELPARAM(s.x, s.y);
        if (s.frame == g_frame) {
            g_scripted = true;
            g_scriptPos = POINT{ s.x, s.y };
            PostMessageW(g_hwnd, WM_MOUSEMOVE, 0, at);
            if (s.button == 1) PostMessageW(g_hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
            if (s.button == 2) PostMessageW(g_hwnd, WM_RBUTTONDOWN, MK_RBUTTON, at);
            logf("script: frame %ld %s at %d,%d", g_frame, s.button == 1 ? "click" : s.button == 2 ? "right click" : "move", s.x, s.y);
        } else if (s.frame + 3 == g_frame && s.button) {
            PostMessageW(g_hwnd, s.button == 1 ? WM_LBUTTONUP : WM_RBUTTONUP, 0, at);
        }
    }
}

static POINT g_lastGamePos;   // the cursor position the game was last given (engine pixels)

bool CursorAnchor(float& mx, float& my, float& gx, float& gy)
{
    if (!g_hwnd) return false;
    POINT c;
    if (g_scripted) c = g_scriptPos;
    else {
        if (!GetCursorPos(&c)) return false;   // not from game code: the real position
        ScreenToClient(g_hwnd, &c);
    }
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    if (c.x < 0 || c.y < 0 || c.x >= rc.right || c.y >= rc.bottom) return false;
    mx = (float)c.x; my = (float)c.y;
    gx = (float)g_lastGamePos.x; gy = (float)g_lastGamePos.y;
    return true;
}

static void* t_GetCursorPos;
static BOOL WINAPI Hook_GetCursorPos(POINT* p)
{
    BOOL r = ((BOOL(WINAPI*)(POINT*))t_GetCursorPos)(p);
    if (r && p && g_hwnd && FromGameCode(_ReturnAddress())) {
        POINT c = *p;
        ScreenToClient(g_hwnd, &c);
        if (g_scripted) c = g_scriptPos;
        POINT gp = ToGame(c.x, c.y);
        g_lastGamePos = gp;
        // Report a screen position whose client coordinates are the game's.
        POINT o = { 0, 0 };
        ClientToScreen(g_hwnd, &o);
        p->x = o.x + gp.x; p->y = o.y + gp.y;
    }
    return r;
}

static void* t_SetCursorPos;
static BOOL WINAPI Hook_SetCursorPos(int x, int y)
{
    if (g_hwnd && FromGameCode(_ReturnAddress())) {
        POINT o = { 0, 0 };
        ClientToScreen(g_hwnd, &o);
        POINT c = FromGame(x - o.x, y - o.y);
        x = o.x + c.x; y = o.y + c.y;
    }
    return ((BOOL(WINAPI*)(int, int))t_SetCursorPos)(x, y);
}

// The game hides the Windows cursor; keep it visible when it is wanted.
static void* t_ShowCursor;
static int WINAPI Hook_ShowCursor(BOOL show)
{
    if (!show && g_set.systemCursor && FromGameCode(_ReturnAddress())) return 0;
    return ((int(WINAPI*)(BOOL))t_ShowCursor)(show);
}

static void* t_ClipCursor;
static BOOL WINAPI Hook_ClipCursor(const RECT* r)
{
    if (r && g_hwnd && FromGameCode(_ReturnAddress())) r = nullptr;   // never trap the cursor in the game's window
    return ((BOOL(WINAPI*)(const RECT*))t_ClipCursor)(r);
}

// ------------------------------------------------------------ diagnostics (Joey)
// The card trunk in memory: one u16 per card from 0xa53ccc, low byte = copies
// owned. 0x5bee30 is Joey's own test "owns a card of the other games", which
// unlocks the option "Ganzes Power of Chaos Kartenset".
static bool g_isJoey;
static void LogTrunk()
{
    int kinds = 0, copies = 0;
    for (const uint8_t* p = (const uint8_t*)0xa53cce; p < (const uint8_t*)0xa54582; p += 2)
        if (*p) { kinds++; copies += *p; }
    int other = ((int(__cdecl*)())0x5bee30)();
    logf("trunk: %d different cards, %d copies; owns cards of other games: %d", kinds, copies, other);
}

// ------------------------------------------------------------ present
static void* t_StretchBlt;
static BOOL WINAPI Hook_StretchBlt(HDC dst, int x, int y, int w, int h, HDC src, int xs, int ys, int ws, int hs, DWORD rop)
{
    HWND wnd = src ? WindowFromDC(dst) : nullptr;
    if (wnd) {
        DIBSECTION ds = {};
        HGDIOBJ bmp = GetCurrentObject(src, OBJ_BITMAP);
        if (bmp && GetObject(bmp, sizeof(ds), &ds) == sizeof(ds) && ds.dsBm.bmBits && ds.dsBm.bmBitsPixel == 32 &&
            ds.dsBm.bmWidth == g_gameW && ds.dsBm.bmHeight == g_gameH) {
            if (!g_hwnd) {
                TakeOverWindow(wnd);
                if (g_set.hd) pack::Prefetch(L"\\title\\");   // title and main menus
            }
            if (wnd == g_hwnd) {
                const uint8_t* bits = (const uint8_t*)ds.dsBm.bmBits;
                int stride = ds.dsBm.bmWidthBytes;
                // The engine writes these bits top row first (it presents the
                // bottom-up DIB with a flipped StretchBlt), like any surface.
                // The engine surface sharing these bits is the screen.
                if (!g_screen) {
                    for (auto& kv : g_layers) {
                        Surf s{ (const uint8_t*)kv.first };
                        if (Readable(kv.first, 0x84) && s.bits() == (const uint8_t*)ds.dsBm.bmBits) { g_screen = kv.first; break; }
                    }
                    if (g_screen) logf("screen surface %p", g_screen);
                }
                static const std::vector<Layer> none;
                auto it = g_screen ? g_layers.find(g_screen) : g_layers.end();
                // The engine redraws the whole screen every frame. Layers not
                // placed in this or the previous frame belong to pictures that
                // are gone; where the screen happens to match them (e.g. black
                // on black) they would paint fragments.
                if (it != g_layers.end())
                    it->second.erase(std::remove_if(it->second.begin(), it->second.end(),
                                                    [](const Layer& l) { return l.frame < g_frame - 1; }),
                                     it->second.end());
                if (g_set.debug && g_isJoey && (g_frame == 300 || g_frame == 900)) LogTrunk();
                trunk::Tick(g_frame);
                PlayScript();
                if (g_set.debug && it != g_layers.end() &&
                    std::find(g_set.shots.begin(), g_set.shots.end(), g_frame) != g_set.shots.end())
                    for (const Layer& l : it->second)
                        logf("layer %dx%d at %.0f,%.0f clip %d,%d-%d,%d keyed %d %ls", l.atom->w, l.atom->h, l.dx, l.dy,
                             l.clip[0], l.clip[1], l.clip[2], l.clip[3], l.keyed, l.atom->hd ? l.atom->hd->path.c_str() : L"(text)");
                int64_t t = Now();
                pack::Pump();
                gpu::Present(bits, stride, it != g_layers.end() ? it->second : none, g_frame);
                g_tPresent += Now() - t;
                if (++g_frame % 300 == 0) {
                    // Present includes waiting for vsync; the blit hooks are pure CPU cost.
                    double ms = 1000.0 / g_qpf.QuadPart / 300;
                    long built = 0, rejected = 0;
                    text::Stats(built, rejected);
                    logf("timing: blit hooks %.2f ms/frame, present %.2f ms/frame, hashed %lld px/frame; text pictures %ld, rejected %ld",
                         g_tBlit * ms, g_tPresent * ms, g_hashedPx / 300, built, rejected);
                    g_tBlit = g_tPresent = g_hashedPx = 0;
                }
                return TRUE;
            }
        }
    }
    return ((BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD))t_StretchBlt)(dst, x, y, w, h, src, xs, ys, ws, hs, rop);
}

// ------------------------------------------------------------ settings
static void LoadSettings()
{
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, L"%spocrender.ini", g_gameDir);
    g_set.hd = GetPrivateProfileIntW(L"render", L"hd", 1, ini) != 0;
    g_set.debug = GetPrivateProfileIntW(L"render", L"debug", 0, ini) != 0;
    g_set.filter = std::clamp((int)GetPrivateProfileIntW(L"render", L"filter", 2, ini), 0, 2);
    g_set.stretch = GetPrivateProfileIntW(L"render", L"stretch", 0, ini) != 0;
    g_set.sides = std::clamp((int)GetPrivateProfileIntW(L"render", L"sides", 1, ini), 0, 1);
    g_set.vsync = GetPrivateProfileIntW(L"render", L"vsync", 1, ini) != 0;
    // cursor = hd (the game's pictures redrawn in HD, at the mouse), windows
    // (the Windows arrow; the hand is erased from the game's pictures) or game
    // (the game draws its own, upscaled). Older inis: system_cursor = 0/1.
    wchar_t cur[16];
    GetPrivateProfileStringW(L"render", L"cursor", L"", cur, 16, ini);
    if (!*cur) wcscpy_s(cur, GetPrivateProfileIntW(L"render", L"system_cursor", 0, ini) ? L"windows" : L"hd");
    g_set.hdCursor = !_wcsicmp(cur, L"hd");
    g_set.systemCursor = !_wcsicmp(cur, L"windows");
    g_set.gamepad = GetPrivateProfileIntW(L"render", L"gamepad", 1, ini) != 0;
    g_set.hdText = GetPrivateProfileIntW(L"render", L"hd_text", 1, ini) != 0;
    g_set.hideOverlays = GetPrivateProfileIntW(L"render", L"hide_overlays", 0, ini) != 0;
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"render", L"hd_dir", L"", buf, 1024, ini);
    g_set.hdDir = buf;
    GetPrivateProfileStringW(L"render", L"trunk_dir", L"", buf, 1024, ini);
    g_set.trunkDir = buf;
    g_set.fixSaves = GetPrivateProfileIntW(L"render", L"fix_saves", 1, ini) != 0;
    g_set.fullDeck = GetPrivateProfileIntW(L"render", L"full_deck", 0, ini) != 0;
    g_set.table3d = GetPrivateProfileIntW(L"render", L"table", 1, ini) != 0;
    g_set.tableTilt = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_tilt", 30, ini), 0, 70);
    g_set.tableFov = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_fov", 60, ini), 20, 120);
    g_set.tableBg = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_bg", 2, ini), 0, 2);
    GetPrivateProfileStringW(L"render", L"table_color", L"203040", buf, 1024, ini);
    g_set.tableColor = wcstoul(buf + (buf[0] == L'#'), nullptr, 16) & 0xFFFFFF;
    g_set.tableFx = GetPrivateProfileIntW(L"render", L"table_fx", 1, ini) != 0;
    g_set.tableHand = GetPrivateProfileIntW(L"render", L"table_hand", 1, ini) != 0;
    g_set.tableHandScale = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_hand_scale", 100, ini), 50, 200);
    g_set.tableBoardScale = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_board_scale", 100, ini), 50, 150);
    g_set.tableDepth = std::clamp((int)GetPrivateProfileIntW(L"render", L"table_depth", 14, ini), 0, 60);
    GetPrivateProfileStringW(L"render", L"shots", L"", buf, 1024, ini);
    for (wchar_t* p = buf; *p;) {
        long f = wcstol(p, &p, 10);
        if (f > 0) g_set.shots.push_back(f);
        while (*p == L' ' || *p == L',') p++;
        if (*p && !iswdigit(*p)) break;
    }
    // script = frame:x:y[:m|:r] ... (client pixels; m = only move, r = right click)
    GetPrivateProfileStringW(L"render", L"script", L"", buf, 1024, ini);
    for (wchar_t* p = buf; *p;) {
        Settings::Step s{};
        s.frame = wcstol(p, &p, 10);
        if (*p++ != L':') break;
        s.x = (int)wcstol(p, &p, 10);
        if (*p++ != L':') break;
        s.y = (int)wcstol(p, &p, 10);
        s.button = 1;
        if (*p == L':') { p++; s.button = *p == L'm' ? 0 : *p == L'r' ? 2 : 1; if (*p) p++; }
        g_set.script.push_back(s);
        while (*p == L' ' || *p == L',') p++;
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    InitializeCriticalSection(&g_logCs);
    g_t0 = GetTickCount();
    GetModuleFileNameW(nullptr, g_gameDir, MAX_PATH);
    *(wcsrchr(g_gameDir, L'\\') + 1) = 0;
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%spocrender.log", g_gameDir);
    _wfopen_s(&g_log, path, L"w");
    LoadSettings();
    logf("pocrender: hd=%d filter=%d debug=%d cursor=%s gamepad=%d hide_overlays=%d", g_set.hd, g_set.filter, g_set.debug,
         g_set.hdCursor ? "hd" : g_set.systemCursor ? "windows" : "game", g_set.gamepad, g_set.hideOverlays);
    QueryPerformanceFrequency(&g_qpf);
    logf("redirect %s", redirect::Install(inst) ? "ok" : "FAILED");

    const EngineAddrs* e = nullptr;
    for (const EngineAddrs& c : ENGINES)
        if (Readable((void*)c.blt, c.proLen) && Readable((void*)c.keyed, c.proLen) &&
            !memcmp((void*)c.blt, c.bltPro, c.proLen) && !memcmp((void*)c.keyed, c.keyedPro, c.proLen)) { e = &c; break; }
    if (!e || !code_hook::Observe(e->blt, Observe_Blt, e->bltPro, e->proLen, e->relCallAt) ||
        !code_hook::Observe(e->keyed, Observe_Keyed, e->keyedPro, e->proLen, e->relCallAt)) {
        logf("engine functions not found (unsupported exe) - renderer disabled");
        return TRUE;
    }
    g_fmtOff = e->fmtOff;
    g_isJoey = !strcmp(e->name, "joey");
    logf("engine: %s", e->name);
    trunk::Install(e->name, g_set.trunkDir, g_set.fixSaves, g_set.fullDeck);
    table::SetGame(e->name);
    logf("other draw functions: %d", InstallOtherDraws(e->name));
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    t_StretchBlt = inline_hook::Install(L"gdi32.dll", "StretchBlt", (void*)Hook_StretchBlt);
    t_GetCursorPos = inline_hook::Install(L"user32.dll", "GetCursorPos", (void*)Hook_GetCursorPos);
    t_SetCursorPos = inline_hook::Install(L"user32.dll", "SetCursorPos", (void*)Hook_SetCursorPos);
    t_ClipCursor = inline_hook::Install(L"user32.dll", "ClipCursor", (void*)Hook_ClipCursor);
    t_ShowCursor = inline_hook::Install(L"user32.dll", "ShowCursor", (void*)Hook_ShowCursor);
    bool alpha = !memcmp((void*)e->alpha, e->alphaPro, e->proLen) &&
                 code_hook::Observe(e->alpha, Observe_Alpha, e->alphaPro, e->proLen, e->relCallAt);
    logf("hooks: StretchBlt %d GetCursorPos %d SetCursorPos %d ClipCursor %d ShowCursor %d alpha %d", !!t_StretchBlt,
         !!t_GetCursorPos, !!t_SetCursorPos, !!t_ClipCursor, !!t_ShowCursor, alpha);
    if (g_set.hd && !pack::Load(g_set.hdDir)) g_set.hd = false;
    pack::LoadCursors(g_set.hdDir);
    if (g_set.gamepad) pad::Start();
    if (g_set.hdText) logf("hd text %s", text::Install() ? "ok" : "FAILED");
    return TRUE;
}

PASSTHROUGH_EXPORT(AcquireDDThreadLock)
PASSTHROUGH_EXPORT(CompleteCreateSysmemSurface)
PASSTHROUGH_EXPORT(D3DParseUnknownCommand)
PASSTHROUGH_EXPORT(DDGetAttachedSurfaceLcl)
PASSTHROUGH_EXPORT(DDInternalLock)
PASSTHROUGH_EXPORT(DDInternalUnlock)
PASSTHROUGH_EXPORT(DSoundHelp)
PASSTHROUGH_EXPORT(DirectDrawCreate)
PASSTHROUGH_EXPORT(DirectDrawCreateClipper)
PASSTHROUGH_EXPORT(DirectDrawCreateEx)
PASSTHROUGH_EXPORT(DirectDrawEnumerateA)
PASSTHROUGH_EXPORT(DirectDrawEnumerateExA)
PASSTHROUGH_EXPORT(DirectDrawEnumerateExW)
PASSTHROUGH_EXPORT(DirectDrawEnumerateW)
PASSTHROUGH_EXPORT(DllCanUnloadNow)
PASSTHROUGH_EXPORT(DllGetClassObject)
PASSTHROUGH_EXPORT(GetDDSurfaceLocal)
PASSTHROUGH_EXPORT(GetOLEThunkData)
PASSTHROUGH_EXPORT(GetSurfaceFromDC)
PASSTHROUGH_EXPORT(RegisterSpecialCase)
PASSTHROUGH_EXPORT(ReleaseDDThreadLock)
PASSTHROUGH_EXPORT(SetAppCompatData)
