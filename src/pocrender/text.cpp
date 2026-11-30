// HD text. The engine writes all text with GDI TextOutW into short-lived DIB
// sections, copies the result into its own surface and blits that like any
// picture. We record every TextOutW per DIB (string, position, font,
// colours) together with the DIB's content before the first call
// ("background"), and after each call remember the recording under the
// content key of the DIB. A surface blitted later with the same content key
// shows that text. Its recording is then replayed twice:
//   1. at the original size onto the background - only if that reproduces
//      the surface bit for bit is the recording complete, otherwise no HD;
//   2. at TEXT_SCALE times the size with antialiased fonts, which becomes the
//      HD picture (the background upscaled underneath).
// Alpha of the HD picture: coverage of the text where the background is the
// colour key (keyed blits), opaque elsewhere.
#include "pocrender.h"
#include <d3d11.h>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <memory>
#include <algorithm>
#include "../common/inline_hook.h"

namespace text {

static const int TEXT_SCALE = 4;
static const size_t MAX_RECORDINGS = 512, MAX_ATOMS = 192, MAX_LIVE = 256;
static const long long MAX_TEXT_PX = 160000;

struct Run {
    std::wstring s;
    int x, y;
    LOGFONTW lf;
    COLORREF color, bk;
    int bkMode, extra;
    UINT align;
};

// Text drawn into one DIB so far.
struct Recording {
    int w, h, stride;
    BITMAPINFOHEADER bih;
    std::shared_ptr<std::vector<uint8_t>> bg;   // content before the first call
    std::shared_ptr<std::vector<uint8_t>> fin;  // content after the last call
    std::vector<Run> runs;
};

struct Live {                       // per live DIB (by bits)
    Recording rec;
    uint64_t lastKey = 0;           // content after our last recorded call
};

static std::unordered_map<const uint8_t*, Live> g_live;
static std::unordered_map<uint64_t, Recording> g_byKey;      // content key -> recording
static std::deque<uint64_t> g_keyOrder;
static std::unordered_set<uint64_t> g_sizes;                 // w << 32 | h of recordings
static std::unordered_map<uint64_t, Atom*> g_atoms;          // content key -> HD text picture
static std::deque<uint64_t> g_atomOrder;
static std::unordered_set<uint64_t> g_failed;
static std::deque<uint64_t> g_words;                         // recent small recordings, newest first
static const size_t MAX_WORDS = 160;
static CRITICAL_SECTION g_cs;
static long g_built, g_rejected;

static bool DibOf(HDC dc, DIBSECTION& ds)
{
    HGDIOBJ bmp = GetCurrentObject(dc, OBJ_BITMAP);
    return bmp && GetObjectW(bmp, sizeof(ds), &ds) == sizeof(ds) && ds.dsBm.bmBits && ds.dsBm.bmBitsPixel == 32;
}

static uint64_t SizeKey(int w, int h) { return ((uint64_t)w << 32) | (uint32_t)h; }

static BOOL WINAPI Hook_TextOutW(HDC dc, int x, int y, LPCWSTR s, int n)
{
    DIBSECTION ds = {};
    // Only DIBs up to MAX_TEXT_PX are recorded: the HD picture is built at
    // TEXT_SCALE^2 times the size (a 32-bit process; words and labels are tiny).
    bool dib = s && n > 0 && DibOf(dc, ds) && ds.dsBmih.biHeight != 0 &&
               (long long)ds.dsBm.bmWidth * abs(ds.dsBm.bmHeight) <= MAX_TEXT_PX;
    Run r;
    if (dib) {
        r.s.assign(s, n);
        r.x = x; r.y = y;
        HGDIOBJ f = GetCurrentObject(dc, OBJ_FONT);
        if (!f || !GetObjectW(f, sizeof(r.lf), &r.lf)) memset(&r.lf, 0, sizeof(r.lf));
        r.color = GetTextColor(dc);
        r.bk = GetBkColor(dc);
        r.bkMode = GetBkMode(dc);
        r.extra = GetTextCharacterExtra(dc);
        r.align = GetTextAlign(dc);
    }
    const uint8_t* bits = dib ? (const uint8_t*)ds.dsBm.bmBits : nullptr;
    int stride = dib ? ds.dsBm.bmWidthBytes : 0, w = dib ? ds.dsBm.bmWidth : 0, h = dib ? abs(ds.dsBm.bmHeight) : 0;
    if (dib) {
        GdiFlush();
        EnterCriticalSection(&g_cs);
        if (g_live.size() > MAX_LIVE && !g_live.count(bits)) g_live.clear();   // DIBs come and go; start over
        Live& L = g_live[bits];
        // A new recording unless the DIB still holds exactly what our last
        // recorded call left there.
        if (L.rec.runs.empty() || L.rec.w != w || L.rec.h != h || ContentKey(bits, stride, w, h) != L.lastKey) {
            L.rec.w = w; L.rec.h = h; L.rec.stride = stride;
            L.rec.bih = ds.dsBmih;
            L.rec.bg = std::make_shared<std::vector<uint8_t>>(bits, bits + (size_t)stride * h);
            L.rec.runs.clear();
        }
        L.rec.runs.push_back(r);
        static int logged;
        if (g_set.debug && logged++ < 40) logf("text: TextOutW %dx%d run %d at %d,%d \"%ls\"", w, h, (int)L.rec.runs.size(), x, y, r.s.c_str());
        LeaveCriticalSection(&g_cs);
    }
    // TextOutW is ExtTextOutW without options. Calling the original through
    // the retargeted stub slot came back into this hook (stack overflow).
    BOOL ok = ExtTextOutW(dc, x, y, 0, nullptr, s, n, nullptr);
    if (dib) {
        GdiFlush();
        uint64_t key = ContentKey(bits, stride, w, h);
        EnterCriticalSection(&g_cs);
        Live& L = g_live[bits];
        L.lastKey = key;
        if (!g_byKey.count(key)) g_keyOrder.push_back(key);
        Recording& rec = g_byKey[key];
        rec = L.rec;
        rec.fin = std::make_shared<std::vector<uint8_t>>(bits, bits + (size_t)stride * h);
        // Small pictures (single words, short labels) are searched for inside
        // composed surfaces later.
        if (h <= 40 && w <= 400) {
            g_words.erase(std::remove(g_words.begin(), g_words.end(), key), g_words.end());
            g_words.push_front(key);
            if (g_words.size() > MAX_WORDS) g_words.pop_back();
        }
        g_sizes.insert(SizeKey(w, h));
        while (g_keyOrder.size() > MAX_RECORDINGS) { g_byKey.erase(g_keyOrder.front()); g_keyOrder.pop_front(); }
        LeaveCriticalSection(&g_cs);
    }
    return ok;
}

bool Install()
{
    InitializeCriticalSection(&g_cs);
    return inline_hook::Install(L"gdi32.dll", "TextOutW", (void*)Hook_TextOutW) != nullptr;
}

// ------------------------------------------------------------ replay
struct Canvas {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr, old = nullptr;
    uint8_t* bits = nullptr;
    int stride = 0;
    Canvas(const BITMAPINFOHEADER& like, int w, int h)
    {
        BITMAPINFO bi = {};
        bi.bmiHeader = like;
        bi.bmiHeader.biWidth = w;
        // Top-down: the engine's DIBs hold their rows top first, whatever the
        // DIBSECTION header claims (replaying bottom-up came out flipped).
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bi.bmiHeader.biSizeImage = 0;
        dc = CreateCompatibleDC(nullptr);
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (bmp) old = (HBITMAP)SelectObject(dc, bmp);
        stride = w * 4;
    }
    ~Canvas()
    {
        if (old) SelectObject(dc, old);
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
    }
};

static void Draw(HDC dc, const Run& r, int scale, BYTE quality, COLORREF color, int bkMode)
{
    LOGFONTW lf = r.lf;
    lf.lfHeight *= scale;
    lf.lfWidth *= scale;
    if (quality) lf.lfQuality = quality;
    HFONT f = CreateFontIndirectW(&lf);
    HGDIOBJ of = SelectObject(dc, f);
    SetTextColor(dc, color);
    SetBkColor(dc, r.bk);
    SetBkMode(dc, bkMode);
    SetTextCharacterExtra(dc, r.extra * scale);
    SetTextAlign(dc, r.align);
    std::vector<INT> dx;
    int x0 = r.x * scale;
    if (scale > 1) {
        // Place every character where it sits at the original size: glyph
        // widths do not scale exactly with the font, so the HD text would
        // drift away from the original glyphs.
        LOGFONTW one = r.lf;
        HFONT f1 = CreateFontIndirectW(&one);
        HDC mdc = CreateCompatibleDC(nullptr);
        HGDIOBJ o1 = SelectObject(mdc, f1);
        SetTextCharacterExtra(mdc, r.extra);
        std::vector<INT> ends(r.s.size());
        std::vector<double> centre;       // ink centre of each glyph at 1x (-1: blank)
        SIZE sz;
        // No lpnFit: with it, only the extents that fit nMaxExtent are filled.
        if (GetTextExtentExPointW(mdc, r.s.c_str(), (int)r.s.size(), 0, nullptr, ends.data(), &sz)) {
            dx.resize(r.s.size());
            for (size_t i = 0; i < r.s.size(); i++) dx[i] = (ends[i] - (i ? ends[i - 1] : 0)) * scale;
            // Small sizes are hinted with very uneven advances (Arial 14: "w"
            // 10 px, "i" 2 px); placing the HD glyphs by them leaves gaps and
            // shifts thin letters off their pixels. Centre each HD glyph on
            // the ink of its original instead.
            static const MAT2 ident = { {0, 1}, {0, 0}, {0, 0}, {0, 1} };
            centre.resize(r.s.size(), -1);
            for (size_t i = 0; i < r.s.size(); i++) {
                GLYPHMETRICS gm;
                if (iswspace(r.s[i]) || GetGlyphOutlineW(mdc, r.s[i], GGO_METRICS, &gm, 0, nullptr, &ident) == GDI_ERROR) continue;
                centre[i] = (i ? ends[i - 1] : 0) + gm.gmptGlyphOrigin.x + gm.gmBlackBoxX * 0.5;
            }
        }
        SelectObject(mdc, o1);
        DeleteDC(mdc);
        DeleteObject(f1);
        if (!dx.empty()) {
            SetTextCharacterExtra(dc, 0);   // already part of the advances
            // Small fonts are hinted tight: at 4x the glyphs are relatively
            // wider and would touch. Narrow the HD font until the string fits
            // the original width.
            int target = 0;
            for (INT v : dx) target += v;
            SIZE nat;
            TEXTMETRICW tm;
            if (GetTextExtentPoint32W(dc, r.s.c_str(), (int)r.s.size(), &nat) && nat.cx > target && GetTextMetricsW(dc, &tm)) {
                lf.lfWidth = std::max(1L, (LONG)(tm.tmAveCharWidth * (double)target / nat.cx));
                HFONT narrow = CreateFontIndirectW(&lf);
                SelectObject(dc, narrow);
                DeleteObject(f);
                f = narrow;
            }
            // Pen positions (relative to x0): the HD font's own spacing,
            // stretched to the original width, but every glyph's ink centre
            // kept within one original pixel of the original glyph's (the
            // text shader only paints near the original glyph pixels).
            static const MAT2 ident = { {0, 1}, {0, 0}, {0, 0}, {0, 1} };
            size_t n = r.s.size();
            std::vector<double> want(n + 1);
            std::vector<INT> nends(n);
            SIZE nsz;
            double k = 1;
            if (GetTextExtentExPointW(dc, r.s.c_str(), (int)n, 0, nullptr, nends.data(), &nsz) && nends[n - 1] > 0)
                k = (double)target / nends[n - 1];
            else
                for (size_t i = 0; i < n; i++) nends[i] = (i ? nends[i - 1] : 0) + dx[i];
            want[0] = 0;
            for (size_t i = 0; i < n; i++) want[i + 1] = nends[i] * k;
            const double tol = scale;
            for (size_t i = 0; i < n; i++) {
                GLYPHMETRICS gm;
                if (centre[i] < 0 || GetGlyphOutlineW(dc, r.s[i], GGO_METRICS, &gm, 0, nullptr, &ident) == GDI_ERROR) continue;
                double off = gm.gmptGlyphOrigin.x + gm.gmBlackBoxX * 0.5, c = centre[i] * scale;
                want[i] = std::clamp(want[i] + off, c - tol, c + tol) - off;
            }
            std::vector<INT> pos(n + 1);
            for (size_t i = 0; i <= n; i++) pos[i] = (INT)floor(want[i] + 0.5);
            // The positions count from the string's left end: right or centre
            // aligned text is drawn left aligned from where its left end is.
            UINT h = r.align & (TA_LEFT | TA_RIGHT | TA_CENTER);
            if (h == TA_RIGHT) x0 -= target;
            else if (h == TA_CENTER) x0 -= target / 2;
            SetTextAlign(dc, (r.align & ~(TA_RIGHT | TA_CENTER)) | TA_LEFT);
            x0 += pos[0];
            for (size_t i = 0; i < n; i++) dx[i] = pos[i + 1] - pos[i];
        }
    }
    ExtTextOutW(dc, x0, r.y * scale, 0, nullptr, r.s.c_str(), (UINT)r.s.size(), dx.empty() ? nullptr : dx.data());
    SelectObject(dc, of);
    DeleteObject(f);
}

static void DumpBmp(const wchar_t* name, const uint8_t* bits, int stride, int w, int h)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s%s.bmp", g_gameDir, name);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") || !f) return;
    BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(54 + w * h * 4), 0, 0, 54 };
    BITMAPINFOHEADER ih = { sizeof(ih), w, -h, 1, 32, BI_RGB };
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (int y = 0; y < h; y++) fwrite(bits + (size_t)y * stride, 4, w, f);
    fclose(f);
}

// Replays the recording at 1:1 and compares with the surface's pixels.
static bool Reproduces(const Recording& d, const uint8_t* now, int stride)
{
    Canvas c(d.bih, d.w, d.h);
    if (!c.bits) return false;
    memcpy(c.bits, d.bg->data(), d.bg->size());
    for (const Run& r : d.runs) Draw(c.dc, r, 1, 0, r.color, r.bkMode);
    GdiFlush();
    int diff = 0;
    for (int y = 0; y < d.h; y++) {
        const uint32_t* a = (const uint32_t*)(c.bits + (size_t)y * d.stride);
        const uint32_t* b = (const uint32_t*)(now + (size_t)y * stride);
        for (int x = 0; x < d.w; x++)
            if ((a[x] ^ b[x]) & 0xFFFFFF) diff++;
    }
    static int dumped;
    if (diff && g_set.debug && dumped < 3) {
        wchar_t n[64];
        swprintf_s(n, L"text_fail%d_replay", dumped);
        DumpBmp(n, c.bits, d.stride, d.w, d.h);
        swprintf_s(n, L"text_fail%d_surface", dumped);
        DumpBmp(n, now, stride, d.w, d.h);
        swprintf_s(n, L"text_fail%d_bg", dumped);
        DumpBmp(n, d.bg->data(), d.stride, d.w, d.h);
        const Run& r = d.runs[0];
        logf("text: %d pixels differ; font \"%ls\" h=%ld w=%ld weight=%ld quality=%d charset=%d color=%06lx bkmode=%d align=%u biHeight=%ld",
             diff, r.lf.lfFaceName, r.lf.lfHeight, r.lf.lfWidth, r.lf.lfWeight, r.lf.lfQuality, r.lf.lfCharSet, r.color,
             r.bkMode, r.align, d.bih.biHeight);
        dumped++;
    }
    return diff == 0;
}

// RGBA (texture byte order) of the HD picture, in DIB memory row order.
static std::vector<uint8_t> BuildHd(const Recording& d, uint32_t key)
{
    const int S = TEXT_SCALE, W = d.w * S, H = d.h * S;
    const uint8_t* bg = d.bg->data();
    std::vector<float> col((size_t)W * H * 3), cover((size_t)W * H, 0.0f);
    std::vector<uint8_t> isKey((size_t)W * H);
    // Background, bilinear upscaled; remember where it is the colour key.
    for (int y = 0; y < H; y++) {
        float fy = std::clamp((y + 0.5f) / S - 0.5f, 0.0f, d.h - 1.0f);
        int y0 = (int)fy, y1 = std::min(y0 + 1, d.h - 1);
        float ty = fy - y0;
        for (int x = 0; x < W; x++) {
            float fx = std::clamp((x + 0.5f) / S - 0.5f, 0.0f, d.w - 1.0f);
            int x0 = (int)fx, x1 = std::min(x0 + 1, d.w - 1);
            float tx = fx - x0;
            auto px = [&](int xx, int yy) { return bg + (size_t)yy * d.stride + xx * 4; };
            size_t i = (size_t)y * W + x;
            for (int c = 0; c < 3; c++) {
                float a = px(x0, y0)[c] + (px(x1, y0)[c] - px(x0, y0)[c]) * tx;
                float b = px(x0, y1)[c] + (px(x1, y1)[c] - px(x0, y1)[c]) * tx;
                col[i * 3 + c] = a + (b - a) * ty;
            }
            uint32_t nearest = *(const uint32_t*)px(std::min((int)(fx + 0.5f), d.w - 1), std::min((int)(fy + 0.5f), d.h - 1));
            isKey[i] = (nearest & 0xFFFFFF) == key;
        }
    }
    // Each run: white-on-black coverage with antialiased glyphs, blended in
    // its colour.
    Canvas m(d.bih, W, H);
    if (!m.bits) return {};
    for (const Run& r : d.runs) {
        memset(m.bits, 0, (size_t)m.stride * H);
        Draw(m.dc, r, S, ANTIALIASED_QUALITY, RGB(255, 255, 255), TRANSPARENT);
        GdiFlush();
        float cr = GetRValue(r.color), cg = GetGValue(r.color), cb = GetBValue(r.color);
        for (int y = 0; y < H; y++) {
            const uint8_t* row = m.bits + (size_t)y * m.stride;
            for (int x = 0; x < W; x++) {
                float a = row[x * 4 + 1] / 255.0f;   // green channel = coverage
                if (a <= 0) continue;
                size_t i = (size_t)y * W + x;
                // In DIB memory the bytes are B, G, R.
                col[i * 3 + 0] += (cb - col[i * 3 + 0]) * a;
                col[i * 3 + 1] += (cg - col[i * 3 + 1]) * a;
                col[i * 3 + 2] += (cr - col[i * 3 + 2]) * a;
                cover[i] = std::max(cover[i], a);
                if (isKey[i]) {   // keyed edge: pure text colour, alpha carries the edge
                    col[i * 3 + 0] = cb; col[i * 3 + 1] = cg; col[i * 3 + 2] = cr;
                }
            }
        }
    }
    std::vector<uint8_t> out((size_t)W * H * 4);
    for (size_t i = 0; i < (size_t)W * H; i++) {
        out[i * 4 + 0] = (uint8_t)std::clamp(col[i * 3 + 2] + 0.5f, 0.0f, 255.0f);   // R
        out[i * 4 + 1] = (uint8_t)std::clamp(col[i * 3 + 1] + 0.5f, 0.0f, 255.0f);   // G
        out[i * 4 + 2] = (uint8_t)std::clamp(col[i * 3 + 0] + 0.5f, 0.0f, 255.0f);   // B
        out[i * 4 + 3] = (uint8_t)(isKey[i] ? std::clamp(cover[i] * 255 + 0.5f, 0.0f, 255.0f) : 255);
    }
    return out;
}

// Frees the textures of a text picture that dropped out of the cache. Layers
// may still point at the atom; they are skipped without textures.
static void Retire(Atom* a)
{
    if (a->snap) { a->snap->Release(); a->snap = nullptr; }
    if (a->hdTex) { a->hdTex->Release(); a->hdTex = nullptr; }
}

// Validates `d` against `pixels` and makes the HD text picture (cached by key).
static Atom* MakeAtom(uint64_t key, const Recording& d, const uint8_t* pixels, int stride)
{
    auto at = g_atoms.find(key);
    if (at != g_atoms.end()) return at->second;
    if (g_failed.count(key)) return nullptr;
    if (!Reproduces(d, pixels, stride)) {
        g_failed.insert(key);
        if (g_rejected++ < 8) logf("text: recording of \"%ls\" (%d runs) does not reproduce %dx%d", d.runs[0].s.c_str(),
                                   (int)d.runs.size(), d.w, d.h);
        return nullptr;
    }
    uint32_t ck = *(const uint32_t*)pixels & 0xFFFFFF;   // engine colour key: pixel (0,0)
    std::vector<uint8_t> rgba = BuildHd(d, ck);
    static int dumpedAtoms;
    if (g_set.debug && dumpedAtoms < 40 && !rgba.empty()) {
        const Run& r = d.runs[0];
        logf("text: atom %d \"%ls\" %dx%d runs %d font \"%ls\" h=%ld w=%ld weight=%ld quality=%d charset=%d out=%d clip=%d pitch=%d extra=%d align=%u",
             dumpedAtoms, r.s.c_str(), d.w, d.h, (int)d.runs.size(), r.lf.lfFaceName, r.lf.lfHeight, r.lf.lfWidth, r.lf.lfWeight,
             r.lf.lfQuality, r.lf.lfCharSet, r.lf.lfOutPrecision, r.lf.lfClipPrecision, r.lf.lfPitchAndFamily, r.extra, r.align);
        wchar_t n[64];
        swprintf_s(n, L"text_atom%02d_1x", dumpedAtoms);
        DumpBmp(n, pixels, stride, d.w, d.h);
        std::vector<uint8_t> bgra(rgba.size());
        for (size_t i = 0; i < rgba.size(); i += 4) { bgra[i] = rgba[i + 2]; bgra[i + 1] = rgba[i + 1]; bgra[i + 2] = rgba[i]; bgra[i + 3] = rgba[i + 3]; }
        swprintf_s(n, L"text_atom%02d_hd", dumpedAtoms);
        DumpBmp(n, bgra.data(), d.w * TEXT_SCALE * 4, d.w * TEXT_SCALE, d.h * TEXT_SCALE);
        dumpedAtoms++;
    }
    ID3D11ShaderResourceView* tex = rgba.empty() ? nullptr : gpu::CreateTexture(rgba.data(), d.w * TEXT_SCALE, d.h * TEXT_SCALE);
    ID3D11ShaderResourceView* snap = tex ? gpu::CreateSnapshot(pixels, stride, d.w, d.h) : nullptr;
    if (!tex || !snap) {
        if (tex) tex->Release();
        return nullptr;
    }
    Atom* a = new Atom{ key, d.w, d.h, nullptr, snap, tex };
    a->ink[0] = d.w; a->ink[1] = d.h; a->ink[2] = 0; a->ink[3] = 0;
    for (int y = 0; y < d.h; y++)
        for (int x = 0; x < d.w; x++)
            if ((*(const uint32_t*)(pixels + (size_t)y * stride + x * 4) & 0xFFFFFF) != ck) {
                a->ink[0] = std::min(a->ink[0], x); a->ink[1] = std::min(a->ink[1], y);
                a->ink[2] = std::max(a->ink[2], x + 1); a->ink[3] = std::max(a->ink[3], y + 1);
            }
    if (a->ink[2] <= a->ink[0]) { a->ink[0] = a->ink[1] = 0; a->ink[2] = d.w; a->ink[3] = d.h; }
    g_atoms[key] = a;
    g_atomOrder.push_back(key);
    while (g_atomOrder.size() > MAX_ATOMS) {
        Retire(g_atoms[g_atomOrder.front()]);
        g_atoms.erase(g_atomOrder.front());
        g_atomOrder.pop_front();
    }
    g_built++;
    return a;
}

Atom* AtomFor(const uint8_t* bits, int stride, int w, int h)
{
    EnterCriticalSection(&g_cs);
    Atom* result = nullptr;
    if (g_sizes.count(SizeKey(w, h))) {
        uint64_t key = ContentKey(bits, stride, w, h);
        auto at = g_atoms.find(key);
        auto rec = g_byKey.find(key);
        if (at != g_atoms.end()) result = at->second;
        else if (rec != g_byKey.end()) result = MakeAtom(key, rec->second, bits, stride);
    }
    LeaveCriticalSection(&g_cs);
    return result;
}

// Words pasted into a bigger surface: find the recent small text pictures
// whose text pixels (all pixels but the colour key) appear there exactly.
static std::unordered_map<uint64_t, std::vector<Found>> g_found;   // surface key -> words
static std::deque<uint64_t> g_foundOrder;

const std::vector<Found>& FindWords(const uint8_t* bits, int stride, int w, int h)
{
    static const std::vector<Found> none;
    if (g_words.empty() || h < 8 || (size_t)w * h > 300000) return none;
    EnterCriticalSection(&g_cs);
    uint64_t skey = ContentKey(bits, stride, w, h);
    auto it = g_found.find(skey);
    // words whose textures were retired (cache full) are looked up again
    if (it != g_found.end() && std::any_of(it->second.begin(), it->second.end(), [](const Found& f) { return !f.atom->snap; })) {
        g_found.erase(it);
        g_foundOrder.erase(std::remove(g_foundOrder.begin(), g_foundOrder.end(), skey), g_foundOrder.end());
        it = g_found.end();
    }
    if (it == g_found.end()) {
        std::vector<Found> found;
        for (uint64_t k : g_words) {
            auto rec = g_byKey.find(k);
            if (rec == g_byKey.end()) continue;
            const Recording& d = rec->second;
            if (d.w > w || d.h > h) continue;
            const uint8_t* fin = d.fin->data();
            uint32_t ck = *(const uint32_t*)fin & 0xFFFFFF;
            std::vector<std::pair<int, uint32_t>> px;   // text pixels: offset in the word, colour
            for (int y = 0; y < d.h; y++)
                for (int x = 0; x < d.w; x++) {
                    uint32_t c = *(const uint32_t*)(fin + (size_t)y * d.stride + x * 4) & 0xFFFFFF;
                    if (c != ck) px.push_back({ y * 65536 + x, c });
                }
            if (px.size() < 6) continue;   // too little to be sure
            int ax = px[0].first & 0xFFFF, ay = px[0].first >> 16;
            for (int y = 0; y + d.h <= h; y++)
                for (int x = 0; x + d.w <= w; x++) {
                    const uint8_t* o = bits + (size_t)y * stride + x * 4;
                    if ((*(const uint32_t*)(o + (size_t)ay * stride + ax * 4) & 0xFFFFFF) != px[0].second) continue;
                    bool all = true;
                    for (auto& p : px) {
                        int qx = p.first & 0xFFFF, qy = p.first >> 16;
                        if ((*(const uint32_t*)(o + (size_t)qy * stride + qx * 4) & 0xFFFFFF) != p.second) { all = false; break; }
                    }
                    if (!all) continue;
                    if (Atom* a = MakeAtom(k, d, fin, d.stride)) found.push_back(Found{ a, x, y, ck });
                }
        }
        if (g_found.size() > 256) { g_found.erase(g_foundOrder.front()); g_foundOrder.pop_front(); }
        g_foundOrder.push_back(skey);
        it = g_found.emplace(skey, std::move(found)).first;
        static int logged;
        if (!it->second.empty() && logged++ < 10) logf("text: %zu words found in a %dx%d surface", it->second.size(), w, h);
    }
    LeaveCriticalSection(&g_cs);
    return it->second;
}

void Stats(long& built, long& rejected) { built = g_built; rejected = g_rejected; }

} // namespace text
