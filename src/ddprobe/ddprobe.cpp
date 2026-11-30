// ddprobe - finds the engine's software blitters.
//
// Loaded as ddraw.dll (everything is passed through to the system ddraw).
// Hooks CreateDIBSection to learn the 800x600 back buffers, then repeatedly
// arms PAGE_GUARD on them. Every first touch of a page traps into our vectored
// handler, which records the faulting EIP plus the chain of return addresses
// into the game's .text, single-steps the instruction and re-arms the page.
// Histograms are written to ddprobe.log next to the exe.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <algorithm>
#include <intrin.h>
#include <map>
#include <string>
#include <vector>
#include "../common/redirect.h"
#include "../common/inline_hook.h"
#include "../common/passthrough.h"
#include "../common/code_hook.h"

static const uint32_t TEXT_LO = 0x401000, TEXT_HI = 0x5DA000;

static CRITICAL_SECTION g_cs;
static FILE* g_log;
static DWORD g_t0;

static void logf(const char* fmt, ...)
{
    if (!g_log) return;
    EnterCriticalSection(&g_cs);
    fprintf(g_log, "[%7.3f] ", (GetTickCount() - g_t0) / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_cs);
}

static uint8_t* g_presentBits;     // DIB bits handed to StretchBlt
static volatile long g_bltFrame = -1;   // frame index whose blits are logged, -1 = off
static long g_bltCalls;

// ---------------------------------------------------------------- buffers
struct Buf { uint8_t* bits; size_t size; int w, h, bpp; };
static std::vector<Buf> g_bufs;
static volatile LONG g_armed;

static void* t_CreateDIBSection;
static HBITMAP WINAPI Hook_CreateDIBSection(HDC dc, const BITMAPINFO* bi, UINT usage, void** bits, HANDLE sec, DWORD off)
{
    HBITMAP h = ((HBITMAP(WINAPI*)(HDC, const BITMAPINFO*, UINT, void**, HANDLE, DWORD))t_CreateDIBSection)(dc, bi, usage, bits, sec, off);
    if (h && bits && *bits && bi) {
        int w = bi->bmiHeader.biWidth, hh = abs(bi->bmiHeader.biHeight), bpp = bi->bmiHeader.biBitCount;
        void* ret = _ReturnAddress();
        logf("CreateDIBSection %dx%dx%d bits=%p caller=%p", w, hh, bpp, *bits, ret);
        if (w >= 640 && hh >= 480) {
            EnterCriticalSection(&g_cs);
            g_bufs.push_back({ (uint8_t*)*bits, (size_t)w * hh * (bpp / 8), w, hh, bpp });
            LeaveCriticalSection(&g_cs);
        }
    }
    return h;
}

// CImage::Create(width, height) in joey_pc.exe (__thiscall). The engine's
// back buffer is a plain heap image, so we learn it here: pixels at this+8.
static const uint32_t JOEY_IMAGE_CREATE = 0x496970;
static const uint8_t JOEY_IMAGE_CREATE_PROLOGUE[5] = { 0x83, 0xEC, 0x2C, 0x53, 0x55 }; // sub esp,2c; push ebx; push ebp
static void* t_ImageCreate;
static int __fastcall Hook_ImageCreate(uint8_t* self, void*, int w, int h)
{
    int r = ((int(__thiscall*)(void*, int, int))t_ImageCreate)(self, w, h);
    if (r == 0 && w >= 640 && h >= 480) {
        uint8_t* bits = *(uint8_t**)(self + 8);
        logf("CImage::Create %dx%d this=%p bits=%p ret=%p", w, h, self, bits, _ReturnAddress());
        EnterCriticalSection(&g_cs);
        g_bufs.push_back({ bits, (size_t)w * h * 4, w, h, 32 });
        LeaveCriticalSection(&g_cs);
    }
    return r;
}

// StretchBlt to a window presents the finished frame. If its source bitmap is
// a DIB section, its bits are the engine's back buffer.
static void* t_StretchBlt;
static long g_presents;
static void ScanReturns(const uint32_t* sp, char* key, int n, int cap);
static BOOL WINAPI Hook_StretchBlt(HDC dst, int x, int y, int w, int h, HDC src, int xs, int ys, int ws, int hs, DWORD rop)
{
    if (src && WindowFromDC(dst)) {
        long f = g_presents;
        if (g_bltFrame >= 0) { logf("---- end of frame %ld (%ld blits)", g_bltFrame, g_bltCalls); g_bltFrame = -1; }
        if (f == 450 || f == 1900 || f == 2000 || f == 2100 || f == 2200 || f == 2400 || f == 2600) { g_bltCalls = 0; g_bltFrame = f; logf("---- begin frame %ld", f); }
    }
    if (src && WindowFromDC(dst) && (g_presents++ % 150) == 0) {
        DIBSECTION ds = {};
        HGDIOBJ bmp = GetCurrentObject(src, OBJ_BITMAP);
        int got = bmp ? GetObject(bmp, sizeof(ds), &ds) : 0;
        char key[96];
        int n = sprintf_s(key, "callers");
        ScanReturns((const uint32_t*)_AddressOfReturnAddress(), key, n, sizeof(key));
        logf("present #%ld src %ldx%ld bpp=%d bits=%p dib=%d %s", g_presents, ds.dsBm.bmWidth, ds.dsBm.bmHeight, ds.dsBm.bmBitsPixel,
             ds.dsBm.bmBits, got == sizeof(ds), key);
        if (got == sizeof(ds) && ds.dsBm.bmBits && ds.dsBm.bmWidth >= 640) {
            uint8_t* bits = (uint8_t*)ds.dsBm.bmBits;
            g_presentBits = bits;
            EnterCriticalSection(&g_cs);
            bool known = false;
            for (auto& b : g_bufs) known |= b.bits == bits;
            if (!known) g_bufs.push_back({ bits, (size_t)ds.dsBm.bmWidthBytes * ds.dsBm.bmHeight, ds.dsBm.bmWidth, ds.dsBm.bmHeight, ds.dsBm.bmBitsPixel });
            LeaveCriticalSection(&g_cs);
        }
    }
    return ((BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD))t_StretchBlt)(dst, x, y, w, h, src, xs, ys, ws, hs, rop);
}

// Final copy of the engine's compose buffer into the output DIB (32bpp path,
// joey_pc.exe 0x4ad530, cdecl). Arguments 2 and 4 point at surface
// descriptors: +4 bits, +8 stride. The source is the real compose buffer.
static const uint8_t JOEY_COPY32_PROLOGUE[8] = { 0x8B, 0x44, 0x24, 0x28, 0x8B, 0x4C, 0x24, 0x24 };
static long g_copyLogged;
static void __cdecl Observe_Copy32(uint32_t* st, uint32_t)
{
    uint8_t* src = (uint8_t*)st[2];
    uint8_t* dst = (uint8_t*)st[4];
    uint8_t* sbits = *(uint8_t**)(src + 4);
    int sstride = *(int*)(src + 8);
    if (g_copyLogged < 12) {
        g_copyLogged++;
        logf("copy32 ret=%08x src desc=%p bits=%p stride=%d | dst desc=%p bits=%p stride=%d | rect-ish %d %d %d %d",
             st[0], src, sbits, sstride, dst, *(void**)(dst + 4), *(int*)(dst + 8), *(int*)(src - 12 + 0xc), *(int*)(src + 0x0), *(int*)(src + 0xc), *(int*)(src + 0x10));
    }
    if (sstride >= 2400) {
        EnterCriticalSection(&g_cs);
        bool known = false;
        for (auto& b : g_bufs) known |= b.bits == sbits;
        if (!known) {
            g_bufs.push_back({ sbits, (size_t)sstride * 600, sstride / 4, 600, 32 });
            logf("compose buffer registered: %p stride %d", sbits, sstride);
        }
        LeaveCriticalSection(&g_cs);
    }
}

// Engine blit (joey_pc.exe 0x4adc10, __thiscall: ecx = destination surface).
// Logged for every call during a few sample frames.
static const uint8_t JOEY_BLT_PROLOGUE[6] = { 0x81, 0xEC, 0x94, 0x00, 0x00, 0x00 };

static std::string Words(const void* p, int n)
{
    std::string r;
    char b[16];
    if (!p || IsBadReadPtr(p, n * 4)) return "?";
    for (int i = 0; i < n; i++) { sprintf_s(b, "%d ", ((const int*)p)[i]); r += b; }
    return r;
}

// A surface is: +0x00 vtable, +0x10 bits, +0x14 stride, +0x18..+0x24 rect
// (left, top, right, bottom), +0x74 pixel format (7 = 32 bpp).
static bool IsSurface(uint32_t p)
{
    if (p < 0x10000 || IsBadReadPtr((void*)p, 0x78)) return false;
    const uint8_t* s = (const uint8_t*)p;
    int fmt = *(int*)(s + 0x74), stride = *(int*)(s + 0x14);
    return fmt > 0 && fmt < 16 && stride > 0 && stride < 0x10000 && *(void**)(s + 0x10);
}

static int SurfW(const uint8_t* s) { return *(int*)(s + 0x20) - *(int*)(s + 0x18); }
static int SurfH(const uint8_t* s) { return *(int*)(s + 0x24) - *(int*)(s + 0x1c); }

static uint64_t HashSurface(const uint8_t* s)
{
    int w = SurfW(s), h = SurfH(s), stride = *(int*)(s + 0x14);
    const uint8_t* bits = *(const uint8_t**)(s + 0x10);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || *(int*)(s + 0x74) != 7 || IsBadReadPtr(bits, (size_t)stride * h)) return 0;
    uint64_t x = 1469598103934665603ull ^ ((uint64_t)w << 32 | h);
    for (int y = 0; y < h; y++) {
        const uint32_t* row = (const uint32_t*)(bits + (size_t)y * stride);
        for (int i = 0; i < w; i++) { x ^= row[i] & 0xFFFFFF; x *= 1099511628211ull; }
    }
    return x;
}

// Writes each distinct source picture once as a 32-bit top-down BMP.
static std::map<uint64_t, int> g_dumped;
static char g_dumpDir[MAX_PATH];
static uint64_t DumpSurface(const uint8_t* s)
{
    uint64_t hsh = HashSurface(s);
    if (!hsh || g_dumped.count(hsh) || g_dumped.size() > 2000) return hsh;
    int w = SurfW(s), h = SurfH(s), stride = *(int*)(s + 0x14);
    const uint8_t* bits = *(const uint8_t**)(s + 0x10);
    g_dumped[hsh] = 1;
    char path[MAX_PATH];
    sprintf_s(path, "%s\\%016llx_%dx%d.bmp", g_dumpDir, hsh, w, h);
    FILE* f;
    if (fopen_s(&f, path, "wb")) return hsh;
    BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(54 + w * h * 4), 0, 0, 54 };
    BITMAPINFOHEADER ih = { sizeof(ih), w, -h, 1, 32, BI_RGB };
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (int y = 0; y < h; y++) fwrite(bits + (size_t)y * stride, 4, w, f);
    fclose(f);
    logf("  dump %016llx %dx%d vt=%08x hdr %s", hsh, w, h, *(uint32_t*)s, Words(s, 30).c_str());
    return hsh;
}

static std::string SurfDesc(uint32_t p, bool dump = true)
{
    if (!IsSurface(p)) return "-";
    const uint8_t* s = (const uint8_t*)p;
    char b[128];
    uint64_t h = dump ? DumpSurface(s) : HashSurface(s);
    sprintf_s(b, "%08x{vt %06x %dx%d str %d fmt %d #%016llx}", p, *(uint32_t*)s, SurfW(s), SurfH(s), *(int*)(s + 0x14), *(int*)(s + 0x74), h);
    return b;
}

static uint32_t g_screen;          // surface whose bits are presented
static long g_offscreenLogged;
static int g_onlyH = -1;           // DDPROBE_H: log only calls touching surfaces of this height
static long g_onlyLogged;
static bool LogThis(uint32_t ecx, const uint32_t* st = nullptr)
{
    if (!g_screen && g_presentBits && IsSurface(ecx) && *(uint8_t**)(ecx + 0x10) == g_presentBits) g_screen = ecx;
    if (g_onlyH >= 0) {
        bool hit = IsSurface(ecx) && SurfH((const uint8_t*)ecx) == g_onlyH;
        for (int i = 1; st && i <= 4 && !hit; i++) hit = IsSurface(st[i]) && SurfH((const uint8_t*)st[i]) == g_onlyH;
        return hit && g_onlyLogged++ < 4000;
    }
    if (g_bltFrame >= 0) return true;
    // Outside sample frames: blits into anything but the screen (composites).
    return g_screen && ecx != g_screen && IsSurface(ecx) && g_offscreenLogged++ < 3000;
}

static void __cdecl Observe_Blt(uint32_t* st, uint32_t ecx)
{
    if (!LogThis(ecx, st)) return;
    g_bltCalls++;
    logf("  blt#%ld ret=%06x dst=%s src=%s x=%d y=%d rect=%08x{%s} p5=%08x p6=%08x{%s}",
         g_bltCalls, st[0], SurfDesc(ecx, false).c_str(), SurfDesc(st[1]).c_str(), st[2], st[3],
         st[4], Words((void*)st[4], 4).c_str(), st[5], st[6], Words((void*)st[6], 2).c_str());
}

// Other draw entry points, logged generically: ecx plus the first stack words,
// each word described as a surface when it looks like one.
static void LogGeneric(const char* tag, uint32_t* st, uint32_t ecx, int n)
{
    if (!LogThis(ecx, st)) return;
    g_bltCalls++;
    std::string a;
    char b[32];
    for (int i = 1; i <= n; i++) {
        if (IsSurface(st[i])) a += SurfDesc(st[i]) + " ";
        else { sprintf_s(b, "%d ", (int)st[i]); a += b; }
    }
    logf("  %s#%ld ret=%06x ecx=%s | %s", tag, g_bltCalls, st[0], SurfDesc(ecx, false).c_str(), a.c_str());
}
static void __cdecl Observe_Keyed(uint32_t* st, uint32_t ecx) { LogGeneric("keyed", st, ecx, 6); }
static void __cdecl Observe_Rot(uint32_t* st, uint32_t ecx) { LogGeneric("rot", st, ecx, 8); }
static void __cdecl Observe_Rot2(uint32_t* st, uint32_t ecx) { LogGeneric("rot2", st, ecx, 8); }
static void __cdecl Observe_Draw(uint32_t* st, uint32_t ecx) { LogGeneric("draw", st, ecx, 7); }

// Surface vtable tracer: every entry of the surface vtables is redirected to
// a stub that reports (index, stack, ecx) and jumps to the original method.
static const uint32_t SURF_VTABLES[] = { 0x5dc6ec, 0x5daac4, 0x5da90c };
static const int VT_FIRST = 0x0c / 4, VT_LAST = 0xbc / 4;
static void __cdecl VtCall(uint32_t idx, uint32_t* st, uint32_t ecx)
{
    char tag[16];
    sprintf_s(tag, "vt+%02x", idx * 4);
    LogGeneric(tag, st, ecx, 7);
}

static void InstallVtTrace()
{
    uint8_t* code = (uint8_t*)VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    for (uint32_t vt : SURF_VTABLES) {
        uint32_t* slots = (uint32_t*)vt;
        DWORD old;
        VirtualProtect(slots, 0xc0, PAGE_READWRITE, &old);
        for (int i = VT_FIRST; i <= VT_LAST; i++) {
            uint32_t orig = slots[i];
            uint8_t* q = code;
            *q++ = 0x60;                                            // pushad
            *q++ = 0x51;                                            // push ecx
            *q++ = 0x8D; *q++ = 0x44; *q++ = 0x24; *q++ = 0x24;     // lea eax,[esp+36]
            *q++ = 0x50;                                            // push eax
            *q++ = 0x6A; *q++ = (uint8_t)i;                         // push i
            *q++ = 0xB8; *(uint32_t*)q = (uint32_t)(uintptr_t)VtCall; q += 4;
            *q++ = 0xFF; *q++ = 0xD0;                               // call eax
            *q++ = 0x83; *q++ = 0xC4; *q++ = 0x0C;                  // add esp,12
            *q++ = 0x61;                                            // popad
            *q = 0xE9; *(int32_t*)(q + 1) = (int32_t)(orig - (uint32_t)(uintptr_t)(q + 5)); q += 5;
            slots[i] = (uint32_t)(uintptr_t)code;
            code = q;
        }
        VirtualProtect(slots, 0xc0, old, &old);
    }
}

// ---------------------------------------------------------------- sampling
static std::map<uint32_t, long> g_eip;            // faulting EIP in .text
static std::map<std::string, long> g_chain;       // eip <- ret1 <- ret2 <- ret3
static std::map<uint32_t, long> g_other;          // faults outside .text, by module base
static thread_local uint8_t* t_rearm;

static bool LooksLikeReturn(uint32_t a)
{
    if (a < TEXT_LO + 6 || a >= TEXT_HI) return false;
    const uint8_t* p = (const uint8_t*)a;
    return p[-5] == 0xE8 || (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) ||
           (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10);
}

// Kept free of C++ objects so it can use SEH.
static void ScanReturns(const uint32_t* sp, char* key, int n, int cap)
{
    int found = 0;
    __try {
        for (int i = 0; i < 160 && found < 4; i++) {
            if (LooksLikeReturn(sp[i])) { n += sprintf_s(key + n, cap - n, " <%06x", sp[i]); found++; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void Record(CONTEXT* c)
{
    uint32_t eip = c->Eip;
    if (eip >= TEXT_LO && eip < TEXT_HI) {
        char key[96];
        int n = sprintf_s(key, "%06x", eip);
        ScanReturns((const uint32_t*)c->Esp, key, n, sizeof(key));
        g_eip[eip]++;
        g_chain[key]++;
    } else {
        HMODULE m = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)eip, &m);
        g_other[(uint32_t)(uintptr_t)m]++;
    }
}

static Buf* BufFor(uint8_t* a)
{
    for (auto& b : g_bufs)
        if (a >= b.bits && a < b.bits + b.size) return &b;
    return nullptr;
}

static LONG CALLBACK Veh(EXCEPTION_POINTERS* ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION) {
        uint8_t* a = (uint8_t*)ep->ExceptionRecord->ExceptionInformation[1];
        EnterCriticalSection(&g_cs);
        Buf* b = BufFor(a);
        // Only writes matter: reads come from the final copy and dominate.
        if (b && ep->ExceptionRecord->ExceptionInformation[0] == 1) Record(ep->ContextRecord);
        LeaveCriticalSection(&g_cs);
        if (!b) return EXCEPTION_CONTINUE_SEARCH;
        if (g_armed) {
            t_rearm = (uint8_t*)((uintptr_t)a & ~0xFFFu);
            ep->ContextRecord->EFlags |= 0x100; // single step, then re-arm
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && t_rearm) {
        DWORD old;
        if (g_armed) VirtualProtect(t_rearm, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
        t_rearm = nullptr;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void Arm(bool on)
{
    EnterCriticalSection(&g_cs);
    std::vector<Buf> bufs = g_bufs;
    LeaveCriticalSection(&g_cs);
    InterlockedExchange(&g_armed, on ? 1 : 0);
    for (auto& b : bufs) {
        DWORD old;
        VirtualProtect(b.bits, b.size, on ? (PAGE_READWRITE | PAGE_GUARD) : PAGE_READWRITE, &old);
    }
}

static void Dump(const char* label)
{
    EnterCriticalSection(&g_cs);
    std::vector<std::pair<long, uint32_t>> e;
    for (auto& kv : g_eip) e.push_back({ kv.second, kv.first });
    std::sort(e.rbegin(), e.rend());
    std::vector<std::pair<long, std::string>> c;
    for (auto& kv : g_chain) c.push_back({ kv.second, kv.first });
    std::sort(c.rbegin(), c.rend());
    fprintf(g_log, "==== %s: %zu buffers\n-- EIP histogram\n", label, g_bufs.size());
    for (size_t i = 0; i < e.size() && i < 60; i++) fprintf(g_log, "%8ld  %06x\n", e[i].first, e[i].second);
    fprintf(g_log, "-- call chains\n");
    for (size_t i = 0; i < c.size() && i < 120; i++) fprintf(g_log, "%8ld  %s\n", c[i].first, c[i].second.c_str());
    fprintf(g_log, "-- faults outside .text by module\n");
    for (auto& kv : g_other) fprintf(g_log, "%8ld  %08x\n", kv.second, kv.first);
    fflush(g_log);
    g_eip.clear();
    g_chain.clear();
    g_other.clear();
    LeaveCriticalSection(&g_cs);
}

// Samples in short windows: at the title screen and later in the demo duel.
static DWORD WINAPI SamplerThread(void*)
{
    const int startSec[] = { 15, 45, 60, 75 };
    char label[64];
    DWORD start = GetTickCount();
    for (int s : startSec) {
        while (GetTickCount() - start < (DWORD)s * 1000) Sleep(50);
        DWORD until = GetTickCount() + 4000;
        while (GetTickCount() < until) {
            Arm(true);
            Sleep(100);
        }
        Arm(false);
        sprintf_s(label, "window @%ds", s);
        Dump(label);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs);
        g_t0 = GetTickCount();
        char path[MAX_PATH];
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        *(strrchr(path, '\\') + 1) = 0;
        strcat_s(path, "ddprobe.log");
        fopen_s(&g_log, path, "w");
        logf("redirect %s", redirect::Install(inst) ? "ok" : "FAILED");
        t_CreateDIBSection = inline_hook::Install(L"gdi32.dll", "CreateDIBSection", (void*)Hook_CreateDIBSection);
        logf("CreateDIBSection hook %s", t_CreateDIBSection ? "ok" : "FAILED");
        t_StretchBlt = inline_hook::Install(L"gdi32.dll", "StretchBlt", (void*)Hook_StretchBlt);
        logf("StretchBlt hook %s", t_StretchBlt ? "ok" : "FAILED");
        t_ImageCreate = code_hook::Install(JOEY_IMAGE_CREATE, (void*)Hook_ImageCreate, JOEY_IMAGE_CREATE_PROLOGUE, 5);
        logf("CImage::Create hook %s", t_ImageCreate ? "ok" : "FAILED (other exe build?)");
        logf("copy32 observer %s", code_hook::Observe(0x4ad530, Observe_Copy32, JOEY_COPY32_PROLOGUE, 8) ? "ok" : "FAILED");
        logf("blt observer %s", code_hook::Observe(0x4adc10, Observe_Blt, JOEY_BLT_PROLOGUE, 6) ? "ok" : "FAILED");
        static const uint8_t keyed[6] = { 0x81, 0xEC, 0x9C, 0x00, 0x00, 0x00 };          // sub esp,9c
        static const uint8_t rot[7] = { 0x83, 0xEC, 0x48, 0x8D, 0x4C, 0x24, 0x04 };     // sub esp,48; lea ecx,[esp+4]
        static const uint8_t rot2[8] = { 0x83, 0xEC, 0x44, 0x53, 0x8B, 0x5C, 0x24, 0x50 }; // sub esp,44; push ebx; mov ebx,[esp+50]
        static const uint8_t draw[5] = { 0x53, 0x8B, 0x5C, 0x24, 0x14 };                // push ebx; mov ebx,[esp+14]
        logf("keyed observer %s", code_hook::Observe(0x4b19b0, Observe_Keyed, keyed, 6) ? "ok" : "FAILED");
        logf("rot observer %s", code_hook::Observe(0x422dd0, Observe_Rot, rot, 7) ? "ok" : "FAILED");
        logf("rot2 observer %s", code_hook::Observe(0x4228f0, Observe_Rot2, rot2, 8) ? "ok" : "FAILED");
        logf("draw observer %s", code_hook::Observe(0x41aeb0, Observe_Draw, draw, 5) ? "ok" : "FAILED");
        if (GetEnvironmentVariableA("DDPROBE_VT", nullptr, 0)) { InstallVtTrace(); logf("vtable trace on"); }
        char hb[16];
        if (GetEnvironmentVariableA("DDPROBE_H", hb, sizeof(hb))) g_onlyH = atoi(hb);
        GetModuleFileNameA(nullptr, g_dumpDir, MAX_PATH);
        strcpy_s(strrchr(g_dumpDir, '\\') + 1, 32, "ddprobe_dump");
        CreateDirectoryA(g_dumpDir, nullptr);
        AddVectoredExceptionHandler(1, Veh);
        if (GetEnvironmentVariableA("DDPROBE_SAMPLE", nullptr, 0))
            CloseHandle(CreateThread(nullptr, 0, SamplerThread, nullptr, 0, nullptr));
    }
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
