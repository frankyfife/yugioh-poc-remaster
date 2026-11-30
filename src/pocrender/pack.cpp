// HD pack: index.tsv (key -> PNG + rotation) and an asynchronous PNG loader.
// PNGs are decoded with WIC on a worker thread; the texture (with mips) is
// created there too, since D3D11 device creation calls are thread-safe.
#include "pocrender.h"
#include <d3d11.h>
#include <wincodec.h>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <math.h>
#include <limits.h>
#include <string.h>

namespace pack {

static std::unordered_map<uint64_t, HdEntry> g_index;
static std::unordered_set<uint64_t> g_sizes;        // w << 32 | h of every indexed picture

struct Slot {
    enum State { Queued, Ready, Failed } state = Queued;
    ID3D11ShaderResourceView* srv = nullptr;   // set by the worker
};
static std::unordered_map<const HdEntry*, Slot> g_slots;   // main thread only
static std::mutex g_mx;
static std::deque<const HdEntry*> g_queue;                // -> worker
static std::deque<std::pair<const HdEntry*, ID3D11ShaderResourceView*>> g_done; // -> main
static HANDLE g_wake;

static void LoadSignatures(const std::wstring& dir);

bool Load(const std::wstring& dir)
{
    std::wstring path = dir + L"\\index.tsv";
    FILE* f = nullptr;
    if (dir.empty() || _wfopen_s(&f, path.c_str(), L"rb") || !f) {
        logf("hd pack: no index at %ls", path.c_str());
        return false;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#') continue;
        unsigned long long key;
        int w, h, rot;
        char hd[512];
        if (sscanf_s(line, "%llx\t%d\t%d\t%d\t%511[^\t\r\n]", &key, &w, &h, &rot, hd, (unsigned)sizeof(hd)) != 5) continue;
        wchar_t whd[512];
        MultiByteToWideChar(CP_UTF8, 0, hd, -1, whd, 512);
        for (wchar_t* p = whd; *p; p++) if (*p == L'/') *p = L'\\';
        bool font = strstr(hd, "font") || strstr(hd, "lp_123");
        // Placeholders (1x1 null, plain-colour dummy screens) are no overlays:
        // their key matches any picture of that colour and size.
        bool overlay = (strstr(hd, "/bust_up/") || strstr(hd, "/duel/phase_name/") || strstr(hd, "/duel/effect/duel_start_") ||
                        strstr(hd, "/duel/effect/duel_win_") || strstr(hd, "/duel/effect/duel_lose_") ||
                        strstr(hd, "/duel/effect/duel_draw_")) &&
                       !strstr(hd, "/null.") && !strstr(hd, "/dummy");
        // The same picture under several names (same content key): a flag
        // holds only if it holds for all of them.
        auto old = g_index.find(key);
        if (old != g_index.end()) { font = font && old->second.font; overlay = overlay && old->second.overlay; }
        g_index[key] = HdEntry{ rot, dir + L"\\" + whd };
        g_index[key].font = font;
        g_index[key].overlay = overlay;
        // Size of the picture as the engine holds it (turned by odd rotations).
        if (rot & 1) std::swap(w, h);
        g_sizes.insert(((uint64_t)w << 32) | (uint32_t)h);
    }
    fclose(f);
    logf("hd pack: %zu keys from %ls", g_index.size(), path.c_str());
    LoadSignatures(dir);
    return !g_index.empty();
}

const HdEntry* Find(uint64_t key)
{
    auto it = g_index.find(key);
    return it == g_index.end() ? nullptr : &it->second;
}

// ------------------------------------------------------------ cursor masks
// cursormask.bin (hdpack.py write_cursor_masks): which pixels of the cursor
// sprites are the hand.
struct CursorMaskEntry { int w, h; std::vector<uint8_t> bits; };
static std::unordered_map<uint64_t, CursorMaskEntry> g_cursors;

void LoadCursors(const std::wstring& dir)
{
    FILE* f = nullptr;
    if (dir.empty() || _wfopen_s(&f, (dir + L"\\cursormask.bin").c_str(), L"rb") || !f) return;
    uint32_t n = 0;
    fread(&n, 4, 1, f);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t key;
        uint16_t wh[2];
        if (fread(&key, 8, 1, f) != 1 || fread(wh, 2, 2, f) != 2) break;
        CursorMaskEntry e{ wh[0], wh[1], std::vector<uint8_t>((wh[0] * wh[1] + 7) / 8) };
        if (fread(e.bits.data(), 1, e.bits.size(), f) != e.bits.size()) break;
        g_cursors[key] = std::move(e);
    }
    fclose(f);
    logf("cursor masks: %zu", g_cursors.size());
}

const std::vector<uint8_t>* CursorMask(uint64_t key, int w, int h)
{
    auto it = g_cursors.find(key);
    return it != g_cursors.end() && it->second.w == w && it->second.h == h ? &it->second.bits : nullptr;
}

bool CursorSize(int w, int h)
{
    for (auto& kv : g_cursors)
        if (kv.second.w == w && kv.second.h == h) return true;
    return false;
}

// ------------------------------------------------------------ card signatures
// Mean colour of a SIG_W x SIG_H grid, as hdpack.py signature().
static const int SIG_W = 20, SIG_H = 29, SIG_N = SIG_W * SIG_H * 3;
struct CardSig { HdEntry entry; uint8_t sig[SIG_N]; };
static std::vector<CardSig> g_cards;

static void LoadSignatures(const std::wstring& dir)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, (dir + L"\\cardsig.bin").c_str(), L"rb") || !f) return;
    uint32_t n = 0;
    fread(&n, 4, 1, f);
    g_cards.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t hdr[128];
        if (fread(hdr, 1, 128, f) != 128 || fread(g_cards[i].sig, 1, SIG_N, f) != SIG_N) { g_cards.resize(i); break; }
        char path[125] = {};
        memcpy(path, hdr + 4, 124);
        wchar_t wp[256];
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 256);
        for (wchar_t* p = wp; *p; p++) if (*p == L'/') *p = L'\\';
        g_cards[i].entry = HdEntry{ hdr[0], dir + L"\\" + wp };
    }
    fclose(f);
    logf("hd pack: %zu card signatures", g_cards.size());
}

// Cards are 200x290; copies keep that shape (upright or turned sideways).
static bool Sideways(int w, int h) { float a = (float)w / h; return a > 1.37f && a < 1.52f; }

bool CardShaped(int w, int h)
{
    float a = (float)w / h;
    return !g_cards.empty() && w >= 24 && h >= 24 && ((a > 0.66f && a < 0.73f) || Sideways(w, h));
}

bool HasSize(int w, int h)
{
    return g_sizes.count(((uint64_t)w << 32) | (uint32_t)h) != 0;
}

const HdEntry* FindCard(const uint8_t* bits, int stride, int w, int h)
{
    if (!CardShaped(w, h)) return nullptr;
    bool sideways = Sideways(w, h);
    uint8_t sig[SIG_N];
    for (int j = 0; j < SIG_H; j++) {
        int y0 = j * h / SIG_H, y1 = (j + 1) * h / SIG_H;
        for (int i = 0; i < SIG_W; i++) {
            int x0 = i * w / SIG_W, x1 = (i + 1) * w / SIG_W;
            double acc[3] = {};
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    const uint8_t* p = bits + (size_t)y * stride + x * 4;
                    acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2];
                }
            double n = (double)(y1 - y0) * (x1 - x0);
            for (int c = 0; c < 3; c++) sig[(j * SIG_W + i) * 3 + c] = (uint8_t)(n > 0 ? floor(acc[c] / n + 0.5) : 0);
        }
    }
    int best = -1;
    double e1 = 1e9, e2 = 1e9;
    for (size_t k = 0; k < g_cards.size(); k++) {
        // Rotation must agree with the orientation of the picture.
        if (((g_cards[k].entry.rot & 1) != 0) != sideways) continue;
        // Stop as soon as this card cannot beat the second best any more.
        int sum = 0, limit = e2 < 1e8 ? (int)(e2 * SIG_N) + 1 : INT_MAX;
        for (int i = 0; i < SIG_N && sum < limit; i += 3)
            sum += abs((int)sig[i] - g_cards[k].sig[i]) + abs((int)sig[i + 1] - g_cards[k].sig[i + 1]) +
                   abs((int)sig[i + 2] - g_cards[k].sig[i + 2]);
        if (sum >= limit) continue;
        double e = (double)sum / SIG_N;
        if (e < e1) { e2 = e1; e1 = e; best = (int)k; }
        else if (e < e2) e2 = e;
    }
    bool ok = best >= 0 && e1 <= 6.0 && e2 - e1 >= 6.0;
    static int logged;
    if (ok || logged++ < 50)
        logf("card match %dx%d: best %.2f (%ls rot %d), next %.2f -> %s", w, h, e1,
         best >= 0 ? g_cards[best].entry.path.c_str() : L"-", best >= 0 ? g_cards[best].entry.rot : 0, e2, ok ? "yes" : "no");
    return ok ? &g_cards[best].entry : nullptr;
}

static ID3D11ShaderResourceView* Decode(IWICImagingFactory* wic, const std::wstring& path)
{
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    if (SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(&w, &h))) {
        std::vector<uint8_t> px((size_t)w * h * 4);
        if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)px.size(), px.data())))
            srv = gpu::CreateTexture(px.data(), (int)w, (int)h);
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return srv;
}

static DWORD WINAPI Worker(void*)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* wic = nullptr;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        for (;;) {
            const HdEntry* e;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                if (g_queue.empty()) break;
                e = g_queue.front();
                g_queue.pop_front();
            }
            ID3D11ShaderResourceView* srv = wic ? Decode(wic, e->path) : nullptr;
            if (!srv) logf("hd pack: cannot load %ls", e->path.c_str());
            std::lock_guard<std::mutex> lk(g_mx);
            g_done.push_back({ e, srv });
        }
    }
}

ID3D11ShaderResourceView* Get(const HdEntry* e)
{
    auto it = g_slots.find(e);
    if (it == g_slots.end()) {
        if (!g_wake) {
            g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            CloseHandle(CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr));
        }
        g_slots[e] = Slot{};
        {
            std::lock_guard<std::mutex> lk(g_mx);
            g_queue.push_back(e);
        }
        SetEvent(g_wake);
        return nullptr;
    }
    Slot& s = it->second;
    return s.state == Slot::Ready ? s.srv : nullptr;
}

void Pump()
{
    std::deque<std::pair<const HdEntry*, ID3D11ShaderResourceView*>> done;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        done.swap(g_done);
    }
    for (auto& d : done) {
        Slot& s = g_slots[d.first];
        s.srv = d.second;
        s.state = d.second ? Slot::Ready : Slot::Failed;
    }
}

// Loads `e` with priority and waits up to `ms` for it (each entry only once,
// so a slow disk cannot stall the game repeatedly).
ID3D11ShaderResourceView* WaitFor(const HdEntry* e, int ms)
{
    static std::unordered_set<const HdEntry*> waited;
    if (ID3D11ShaderResourceView* srv = Get(e)) return srv;
    if (!waited.insert(e).second) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = std::find(g_queue.begin(), g_queue.end(), e);
        if (it != g_queue.end()) { g_queue.erase(it); g_queue.push_front(e); }
    }
    SetEvent(g_wake);
    DWORD until = GetTickCount() + ms;
    while (GetTickCount() < until) {
        Sleep(2);
        Pump();
        auto it = g_slots.find(e);
        if (it != g_slots.end() && it->second.state != Slot::Queued) break;
    }
    return Get(e);
}

// Queues every picture whose path contains `part` (e.g. the title screens).
void Prefetch(const wchar_t* part)
{
    int n = 0;
    for (auto& kv : g_index)
        if (kv.second.path.find(part) != std::wstring::npos) { Get(&kv.second); n++; }
    logf("hd pack: prefetching %d pictures (%ls)", n, part);
}

} // namespace pack
