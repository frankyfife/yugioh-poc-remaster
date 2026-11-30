// ddtrace - DirectDraw call tracer for Yu-Gi-Oh! Power of Chaos.
//
// Loaded as ddraw.dll from the game folder (pulled in by cnc-ddraw's winmm.dll
// proxy). The games load the system ddraw.dll by full path and resolve its
// exports with GetProcAddress, so we patch the exe's GetProcAddress import and
// hand out our own DirectDrawCreate/Ex. Every COM object the game gets is
// instrumented by patching its vtable: a few creation methods get typed hooks,
// everything else goes through a generic counting thunk that also logs the
// arguments of the interesting calls. Output: ddtrace.log next to the exe.
#define WIN32_LEAN_AND_MEAN
#define INITGUID
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>
#include <stdio.h>
#include <stdint.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "../common/redirect.h"

// ---------------------------------------------------------------- logging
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

// ---------------------------------------------------------------- interface tables
enum IfType { T_DD1, T_DD2, T_DD4, T_DD7, T_S1, T_S2, T_S3, T_S4, T_S7, T_PAL, T_CLIP, T_OTHER, T_COUNT };
static const char* kTypeName[T_COUNT] = { "DD1", "DD2", "DD4", "DD7", "S1", "S2", "S3", "S4", "S7", "PAL", "CLIP", "OTHER" };

static const char* kDD[] = { "QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette",
    "CreateSurface", "DuplicateSurface", "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface", "GetCaps",
    "GetDisplayMode", "GetFourCCCodes", "GetGDISurface", "GetMonitorFrequency", "GetScanLine",
    "GetVerticalBlankStatus", "Initialize", "RestoreDisplayMode", "SetCooperativeLevel", "SetDisplayMode",
    "WaitForVerticalBlank", "GetAvailableVidMem", "GetSurfaceFromDC", "RestoreAllSurfaces",
    "TestCooperativeLevel", "GetDeviceIdentifier", "StartModeTest", "EvaluateMode" };
static const char* kS[] = { "QueryInterface", "AddRef", "Release", "AddAttachedSurface", "AddOverlayDirtyRect",
    "Blt", "BltBatch", "BltFast", "DeleteAttachedSurface", "EnumAttachedSurfaces", "EnumOverlayZOrders", "Flip",
    "GetAttachedSurface", "GetBltStatus", "GetCaps", "GetClipper", "GetColorKey", "GetDC", "GetFlipStatus",
    "GetOverlayPosition", "GetPalette", "GetPixelFormat", "GetSurfaceDesc", "Initialize", "IsLost", "Lock",
    "ReleaseDC", "Restore", "SetClipper", "SetColorKey", "SetOverlayPosition", "SetPalette", "Unlock",
    "UpdateOverlay", "UpdateOverlayDisplay", "UpdateOverlayZOrder", "GetDDInterface", "PageLock", "PageUnlock",
    "SetSurfaceDesc", "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetUniquenessValue",
    "ChangeUniquenessValue", "SetPriority", "GetPriority", "SetLOD", "GetLOD" };
static const char* kPal[] = { "QueryInterface", "AddRef", "Release", "GetCaps", "GetEntries", "Initialize", "SetEntries" };
static const char* kClip[] = { "QueryInterface", "AddRef", "Release", "GetClipList", "GetHWnd", "Initialize",
    "IsClipListChanged", "SetClipList", "SetHWnd" };

static int MethodCount(IfType t)
{
    switch (t) {
    case T_DD1: return 23; case T_DD2: return 24; case T_DD4: return 28; case T_DD7: return 30;
    case T_S1: return 36; case T_S2: return 39; case T_S3: return 40; case T_S4: return 45; case T_S7: return 49;
    case T_PAL: return 7; case T_CLIP: return 9; default: return 3;
    }
}
static bool IsDD(IfType t) { return t <= T_DD7; }
static bool IsSurf(IfType t) { return t >= T_S1 && t <= T_S7; }
static const char* MethodName(IfType t, int i)
{
    if (IsDD(t)) return kDD[i];
    if (IsSurf(t)) return kS[i];
    if (t == T_PAL) return kPal[i];
    if (t == T_CLIP) return kClip[i];
    return i == 0 ? "QueryInterface" : i == 1 ? "AddRef" : "Release";
}

// One hooked vtable: original entries + interface type.
struct HookedVtbl { IfType type; void** vtbl; std::vector<void*> orig; };
static std::vector<HookedVtbl*> g_vtbls;           // index = vtable id
static std::map<void**, int> g_vtblIndex;

static void* Orig(void* obj, int slot)
{
    void** vt = *(void***)obj;
    auto it = g_vtblIndex.find(vt);
    return it == g_vtblIndex.end() ? vt[slot] : g_vtbls[it->second]->orig[slot];
}
static IfType TypeOf(void* obj)
{
    auto it = g_vtblIndex.find(*(void***)obj);
    return it == g_vtblIndex.end() ? T_OTHER : g_vtbls[it->second]->type;
}

// ---------------------------------------------------------------- surface registry
struct SurfInfo { int id; DWORD w, h, caps, bpp, rmask, ckFlags; bool primary, back; };
static std::map<void*, SurfInfo> g_surf;
static int g_nextSurf = 1;
static void* g_primary;

static SurfInfo* Surf(void* s)
{
    auto it = g_surf.find(s);
    return it == g_surf.end() ? nullptr : &it->second;
}
static int SurfId(void* s)
{
    if (!s) return 0;
    SurfInfo* i = Surf(s);
    return i ? i->id : -1;
}

// ---------------------------------------------------------------- statistics / frames
static long g_frame;
static std::map<std::string, long> g_counts;   // per-interval call counts
static std::map<std::string, long> g_blitSizes; // "WxH->dst" histogram per interval
static bool DetailFrame() { return g_frame == 90 || g_frame % 600 == 300; }

static void EndFrame(const char* how)
{
    if (DetailFrame()) logf("---- end of frame %ld (%s)", g_frame, how);
    g_frame++;
    if (g_frame % 300 == 0) {
        std::string s;
        char buf[128];
        for (auto& kv : g_counts) { sprintf_s(buf, "%s=%ld ", kv.first.c_str(), kv.second); s += buf; }
        logf("STATS frames %ld-%ld: %s", g_frame - 300, g_frame - 1, s.c_str());
        s.clear();
        std::vector<std::pair<long, std::string>> top;
        for (auto& kv : g_blitSizes) top.push_back({ kv.second, kv.first });
        std::sort(top.rbegin(), top.rend());
        for (size_t i = 0; i < top.size() && i < 25; i++) { sprintf_s(buf, "%s x%ld, ", top[i].second.c_str(), top[i].first); s += buf; }
        logf("BLIT-SRC top: %s", s.c_str());
        g_counts.clear();
        g_blitSizes.clear();
    }
    if (DetailFrame()) logf("---- begin frame %ld", g_frame);
}

static std::string RectStr(const RECT* r)
{
    if (!r) return "full";
    char b[64];
    sprintf_s(b, "(%ld,%ld)-(%ld,%ld)", r->left, r->top, r->right, r->bottom);
    return b;
}

// Called for every instrumented method before it runs. `st` points at the
// return address; st[1] is `this`, st[2..] are the arguments.
static void __cdecl OnCall(int id, uint32_t* st)
{
    int vid = id >> 6, slot = id & 63;
    HookedVtbl* hv = g_vtbls[vid];
    const char* m = MethodName(hv->type, slot);
    EnterCriticalSection(&g_cs);
    g_counts[std::string(kTypeName[hv->type]) + "::" + m]++;
    LeaveCriticalSection(&g_cs);
    void* self = (void*)st[1];
    bool detail = DetailFrame();

    if (IsSurf(hv->type)) {
        SurfInfo* si = Surf(self);
        int sid = si ? si->id : -1;
        switch (slot) {
        case 5: { // Blt(dstRect, src, srcRect, flags, fx)
            RECT* dr = (RECT*)st[2]; void* src = (void*)st[3]; RECT* sr = (RECT*)st[4]; DWORD fl = st[5];
            DDBLTFX* fx = (DDBLTFX*)st[6];
            SurfInfo* ss = Surf(src);
            char key[96];
            sprintf_s(key, "Blt %lux%lu->#%d", ss ? ss->w : 0, ss ? ss->h : 0, sid);
            g_blitSizes[key]++;
            if (detail) {
                std::string extra;
                if ((fl & DDBLT_COLORFILL) && fx) { char b[32]; sprintf_s(b, " fill=%08lx", fx->dwFillColor); extra = b; }
                logf("  Blt dst#%d %s <- src#%d %s flags=%08lx%s", sid, RectStr(dr).c_str(), SurfId(src), RectStr(sr).c_str(), fl, extra.c_str());
            }
            if (self == g_primary) EndFrame("Blt to primary");
            break; }
        case 7: { // BltFast(x, y, src, srcRect, trans)
            void* src = (void*)st[4]; RECT* sr = (RECT*)st[5];
            SurfInfo* ss = Surf(src);
            char key[96];
            sprintf_s(key, "BltFast %lux%lu->#%d", ss ? ss->w : 0, ss ? ss->h : 0, sid);
            g_blitSizes[key]++;
            if (detail) logf("  BltFast dst#%d @(%ld,%ld) <- src#%d %s trans=%lx", sid, (long)st[2], (long)st[3], SurfId(src), RectStr(sr).c_str(), st[6]);
            if (self == g_primary) EndFrame("BltFast to primary");
            break; }
        case 11: // Flip
            if (detail) logf("  Flip #%d target=%d flags=%lx", sid, SurfId((void*)st[2]), st[3]);
            EndFrame("Flip");
            break;
        case 17: if (detail) logf("  GetDC #%d", sid); break;
        case 26: if (detail) logf("  ReleaseDC #%d", sid); break;
        case 25: // Lock(rect, desc, flags, event)
            if (detail || !si || !si->primary) {
                static std::set<int> seen;
                if (detail || seen.insert(sid).second)
                    logf("  Lock #%d %s flags=%08lx (%lux%lu)%s", sid, RectStr((RECT*)st[2]).c_str(), st[4], si ? si->w : 0, si ? si->h : 0, detail ? "" : " [first]");
            }
            break;
        case 32: if (detail) logf("  Unlock #%d", sid); break;
        case 29: { // SetColorKey(flags, ck)
            DDCOLORKEY* ck = (DDCOLORKEY*)st[3];
            static std::set<int> seen;
            if (seen.insert(sid).second)
                logf("SetColorKey #%d flags=%lx key=%lx..%lx (%lux%lu)", sid, st[2], ck ? ck->dwColorSpaceLowValue : 0, ck ? ck->dwColorSpaceHighValue : 0, si ? si->w : 0, si ? si->h : 0);
            if (si) si->ckFlags = st[2];
            break; }
        case 28: logf("SetClipper #%d clip=%p", sid, (void*)st[2]); break;
        case 31: logf("SetPalette #%d", sid); break;
        case 2: break; // Release: too noisy
        default:
            if (detail && slot > 2) logf("  S::%s #%d", kS[slot], sid);
        }
    } else if (IsDD(hv->type)) {
        switch (slot) {
        case 20: logf("SetCooperativeLevel hwnd=%p flags=%lx", (void*)st[2], st[3]); break;
        case 21:
            if (hv->type == T_DD1) logf("SetDisplayMode %lux%lux%lu", st[2], st[3], st[4]);
            else logf("SetDisplayMode %lux%lux%lu @%lu flags=%lx", st[2], st[3], st[4], st[5], st[6]);
            break;
        case 22: if (detail) logf("  WaitForVerticalBlank flags=%lx", st[2]); break;
        case 6: case 0: case 1: case 2: break;
        default: logf("DD::%s", kDD[slot]);
        }
    } else if (slot > 2) {
        logf("%s::%s", kTypeName[hv->type], MethodName(hv->type, slot));
    }
}

// Generic thunk: eax = id. Saves registers, logs, restores and jumps to the
// original method with the untouched stack.
static void** g_origFlat; // [vid*64+slot]
extern "C" __declspec(naked) void CommonThunk()
{
    __asm {
        pushad
        lea ecx, [esp + 32]
        push ecx
        push eax
        call OnCall
        add esp, 8
        popad
        mov ecx, g_origFlat
        jmp dword ptr [ecx + eax * 4]
    }
}

static uint8_t* g_stubMem;
static int g_stubUsed;
static void* MakeStub(int id)
{
    if (!g_stubMem) g_stubMem = (uint8_t*)VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    uint8_t* p = g_stubMem + g_stubUsed;
    g_stubUsed += 16;
    p[0] = 0xB8; *(int32_t*)(p + 1) = id;                                   // mov eax, id
    p[5] = 0xE9; *(int32_t*)(p + 6) = (int32_t)((uint8_t*)CommonThunk - (p + 10)); // jmp CommonThunk
    return p;
}

// Typed hooks (declared below) for methods whose results must be instrumented.
static void HookObject(void* obj, IfType t);
static IfType TypeFromIID(REFIID iid);

static HRESULT __stdcall Hook_QueryInterface(IUnknown* self, REFIID iid, void** out)
{
    auto fn = (HRESULT(__stdcall*)(IUnknown*, REFIID, void**))Orig(self, 0);
    HRESULT hr = fn(self, iid, out);
    IfType t = TypeFromIID(iid);
    wchar_t g[64];
    StringFromGUID2(iid, g, 64);
    logf("QueryInterface from %s %ls -> %s hr=%08lx", kTypeName[TypeOf(self)], g, kTypeName[t], hr);
    if (SUCCEEDED(hr) && *out && t != T_OTHER) {
        if (IsSurf(t) && IsSurf(TypeOf(self))) { auto it = g_surf.find(self); if (it != g_surf.end()) g_surf[*out] = it->second; if (self == g_primary) g_primary = *out; }
        HookObject(*out, t);
    }
    return hr;
}

static IfType SurfTypeFor(IfType dd) { return dd == T_DD7 ? T_S7 : dd == T_DD4 ? T_S4 : T_S1; }

static void RegisterSurface(void* s, IfType st, const char* how)
{
    SurfInfo si = {};
    si.id = g_nextSurf++;
    DDSURFACEDESC2 d = {};
    d.dwSize = (st == T_S4 || st == T_S7) ? sizeof(DDSURFACEDESC2) : sizeof(DDSURFACEDESC);
    auto gsd = (HRESULT(__stdcall*)(void*, void*))Orig(s, 22);
    if (SUCCEEDED(gsd(s, &d))) {
        si.w = d.dwWidth; si.h = d.dwHeight; si.caps = d.ddsCaps.dwCaps;
        si.bpp = d.ddpfPixelFormat.dwRGBBitCount; si.rmask = d.ddpfPixelFormat.dwRBitMask;
        si.primary = (si.caps & DDSCAPS_PRIMARYSURFACE) != 0;
        si.back = (si.caps & DDSCAPS_BACKBUFFER) != 0;
    }
    if (si.primary) g_primary = s;
    g_surf[s] = si;
    logf("SURFACE #%d %s %lux%lu %lubpp R=%08lx caps=%08lx%s%s ckflags-in-desc=%lx", si.id, how, si.w, si.h, si.bpp,
         si.rmask, si.caps, si.primary ? " PRIMARY" : "", si.back ? " BACKBUFFER" : "", d.dwFlags & (DDSD_CKSRCBLT | DDSD_CKDESTBLT));
}

static HRESULT __stdcall Hook_CreateSurface(void* self, DDSURFACEDESC2* desc, void** out, IUnknown* outer)
{
    auto fn = (HRESULT(__stdcall*)(void*, DDSURFACEDESC2*, void**, IUnknown*))Orig(self, 6);
    HRESULT hr = fn(self, desc, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        IfType st = SurfTypeFor(TypeOf(self));
        HookObject(*out, st);
        RegisterSurface(*out, st, "CreateSurface");
        if (desc && (desc->dwFlags & DDSD_BACKBUFFERCOUNT)) logf("  (backbuffer count %lu)", desc->dwBackBufferCount);
    } else {
        logf("CreateSurface failed hr=%08lx", hr);
    }
    return hr;
}

static HRESULT __stdcall Hook_GetAttachedSurface(void* self, DDSCAPS2* caps, void** out)
{
    auto fn = (HRESULT(__stdcall*)(void*, DDSCAPS2*, void**))Orig(self, 12);
    HRESULT hr = fn(self, caps, out);
    if (SUCCEEDED(hr) && out && *out && !Surf(*out)) {
        IfType st = TypeOf(self);
        HookObject(*out, st);
        RegisterSurface(*out, st, "GetAttachedSurface");
    }
    return hr;
}

static HRESULT __stdcall Hook_CreatePalette(void* self, DWORD flags, PALETTEENTRY* e, void** out, IUnknown* outer)
{
    auto fn = (HRESULT(__stdcall*)(void*, DWORD, PALETTEENTRY*, void**, IUnknown*))Orig(self, 5);
    HRESULT hr = fn(self, flags, e, out, outer);
    logf("CreatePalette flags=%lx hr=%08lx", flags, hr);
    if (SUCCEEDED(hr) && out && *out) HookObject(*out, T_PAL);
    return hr;
}

static HRESULT __stdcall Hook_CreateClipper(void* self, DWORD flags, void** out, IUnknown* outer)
{
    auto fn = (HRESULT(__stdcall*)(void*, DWORD, void**, IUnknown*))Orig(self, 4);
    HRESULT hr = fn(self, flags, out, outer);
    logf("CreateClipper hr=%08lx", hr);
    if (SUCCEEDED(hr) && out && *out) HookObject(*out, T_CLIP);
    return hr;
}

static void HookObject(void* obj, IfType t)
{
    void** vt = *(void***)obj;
    if (g_vtblIndex.count(vt)) return;
    int n = MethodCount(t);
    HookedVtbl* hv = new HookedVtbl{ t, vt, std::vector<void*>(vt, vt + n) };
    int vid = (int)g_vtbls.size();
    g_vtbls.push_back(hv);
    g_vtblIndex[vt] = vid;
    for (int i = 0; i < n; i++) g_origFlat[vid * 64 + i] = vt[i];

    DWORD old;
    VirtualProtect(vt, n * sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    for (int i = 0; i < n; i++) {
        void* h = nullptr;
        if (i == 0) h = (void*)Hook_QueryInterface;
        else if (IsDD(t) && i == 6) h = (void*)Hook_CreateSurface;
        else if (IsDD(t) && i == 5) h = (void*)Hook_CreatePalette;
        else if (IsDD(t) && i == 4) h = (void*)Hook_CreateClipper;
        else if (IsSurf(t) && i == 12) h = (void*)Hook_GetAttachedSurface;
        vt[i] = h ? h : MakeStub(vid * 64 + i);
    }
    VirtualProtect(vt, n * sizeof(void*), old, &old);
    logf("hooked vtable %p as %s (%d methods)", vt, kTypeName[t], n);
}

static IfType TypeFromIID(REFIID iid)
{
    if (iid == IID_IDirectDraw) return T_DD1;
    if (iid == IID_IDirectDraw2) return T_DD2;
    if (iid == IID_IDirectDraw4) return T_DD4;
    if (iid == IID_IDirectDraw7) return T_DD7;
    if (iid == IID_IDirectDrawSurface) return T_S1;
    if (iid == IID_IDirectDrawSurface2) return T_S2;
    if (iid == IID_IDirectDrawSurface3) return T_S3;
    if (iid == IID_IDirectDrawSurface4) return T_S4;
    if (iid == IID_IDirectDrawSurface7) return T_S7;
    if (iid == IID_IDirectDrawPalette) return T_PAL;
    if (iid == IID_IDirectDrawClipper) return T_CLIP;
    return T_OTHER;
}

// ---------------------------------------------------------------- exports / IAT hook
typedef HRESULT(WINAPI* PFN_DDC)(GUID*, void**, IUnknown*);
typedef HRESULT(WINAPI* PFN_DDCEX)(GUID*, void**, REFIID, IUnknown*);
typedef HRESULT(WINAPI* PFN_DDEA)(LPDDENUMCALLBACKA, void*);
static HMODULE g_sysDDraw;
static PFN_DDC g_realCreate;
static PFN_DDCEX g_realCreateEx;

static HMODULE SysDDraw()
{
    if (!g_sysDDraw) {
        g_sysDDraw = redirect::LoadSystemDDraw();
        g_realCreate = (PFN_DDC)GetProcAddress(g_sysDDraw, "DirectDrawCreate");
        g_realCreateEx = (PFN_DDCEX)GetProcAddress(g_sysDDraw, "DirectDrawCreateEx");
    }
    return g_sysDDraw;
}

extern "C" HRESULT WINAPI Trace_DirectDrawCreate(GUID* guid, void** out, IUnknown* outer)
{
    SysDDraw();
    HRESULT hr = g_realCreate(guid, out, outer);
    logf("DirectDrawCreate hr=%08lx", hr);
    if (SUCCEEDED(hr)) HookObject(*out, T_DD1);
    return hr;
}

extern "C" HRESULT WINAPI Trace_DirectDrawCreateEx(GUID* guid, void** out, REFIID iid, IUnknown* outer)
{
    SysDDraw();
    HRESULT hr = g_realCreateEx(guid, out, iid, outer);
    logf("DirectDrawCreateEx hr=%08lx", hr);
    if (SUCCEEDED(hr)) HookObject(*out, T_DD7);
    return hr;
}

extern "C" HRESULT WINAPI Trace_DirectDrawEnumerateA(LPDDENUMCALLBACKA cb, void* ctx)
{
    logf("DirectDrawEnumerateA");
    return ((PFN_DDEA)GetProcAddress(SysDDraw(), "DirectDrawEnumerateA"))(cb, ctx);
}

extern "C" HRESULT WINAPI Trace_DirectDrawEnumerateExA(LPDDENUMCALLBACKEXA cb, void* ctx, DWORD flags)
{
    logf("DirectDrawEnumerateExA flags=%lx", flags);
    return ((HRESULT(WINAPI*)(LPDDENUMCALLBACKEXA, void*, DWORD))GetProcAddress(SysDDraw(), "DirectDrawEnumerateExA"))(cb, ctx, flags);
}

extern "C" HRESULT WINAPI Trace_DirectDrawCreateClipper(DWORD flags, void** out, IUnknown* outer)
{
    logf("DirectDrawCreateClipper");
    return ((HRESULT(WINAPI*)(DWORD, void**, IUnknown*))GetProcAddress(SysDDraw(), "DirectDrawCreateClipper"))(flags, out, outer);
}

// The games create DirectDraw through COM (CoCreateInstance(CLSID_DirectDraw)),
// which ends up in DllGetClassObject. Wrap the class factory's CreateInstance.
static void* g_cfOrigCreate;
static HRESULT __stdcall Hook_CF_CreateInstance(IClassFactory* self, IUnknown* outer, REFIID iid, void** out)
{
    auto fn = (HRESULT(__stdcall*)(IClassFactory*, IUnknown*, REFIID, void**))g_cfOrigCreate;
    HRESULT hr = fn(self, outer, iid, out);
    wchar_t g[64];
    StringFromGUID2(iid, g, 64);
    IfType t = TypeFromIID(iid);
    logf("ClassFactory::CreateInstance %ls -> %s hr=%08lx", g, kTypeName[t], hr);
    if (SUCCEEDED(hr) && out && *out && t != T_OTHER) HookObject(*out, t);
    return hr;
}

extern "C" HRESULT WINAPI Trace_DllGetClassObject(REFCLSID clsid, REFIID iid, void** out)
{
    auto fn = (HRESULT(WINAPI*)(REFCLSID, REFIID, void**))GetProcAddress(SysDDraw(), "DllGetClassObject");
    HRESULT hr = fn(clsid, iid, out);
    wchar_t g[64];
    StringFromGUID2(clsid, g, 64);
    logf("DllGetClassObject %ls hr=%08lx", g, hr);
    if (SUCCEEDED(hr) && out && *out && !g_cfOrigCreate) {
        void** vt = *(void***)*out;
        g_cfOrigCreate = vt[3];
        DWORD old;
        VirtualProtect(&vt[3], 4, PAGE_EXECUTE_READWRITE, &old);
        vt[3] = (void*)Hook_CF_CreateInstance;
        VirtualProtect(&vt[3], 4, old, &old);
    }
    return hr;
}

static FARPROC WINAPI Hook_GetProcAddress(HMODULE mod, LPCSTR name)
{
    FARPROC p = GetProcAddress(mod, name);
    if (HIWORD(name)) {
        char path[MAX_PATH] = "";
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* base = strrchr(path, '\\');
        base = base ? base + 1 : path;
        if (!_stricmp(base, "ddraw.dll")) {
            logf("GetProcAddress(%s, %s)", path, name);
            if (!strcmp(name, "DirectDrawCreate")) return (FARPROC)Trace_DirectDrawCreate;
            if (!strcmp(name, "DirectDrawCreateEx")) return (FARPROC)Trace_DirectDrawCreateEx;
        } else if (!_stricmp(base, "d3d8.dll") || !_stricmp(base, "d3d9.dll") || !_stricmp(base, "dinput.dll") || !_stricmp(base, "dinput8.dll")) {
            logf("GetProcAddress(%s, %s)", path, name);
        }
    }
    return p;
}

static HMODULE WINAPI Hook_LoadLibraryA(LPCSTR name)
{
    HMODULE h = LoadLibraryA(name);
    logf("LoadLibraryA(%s) -> %p", name ? name : "(null)", h);
    return h;
}

static void PatchIAT(HMODULE exe, const char* dll, const char* func, void* hook)
{
    auto base = (uint8_t*)exe;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((char*)(base + imp->Name), dll)) continue;
        auto names = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto slots = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((char*)ibn->Name, func)) continue;
            DWORD old;
            VirtualProtect(&slots->u1.Function, 4, PAGE_READWRITE, &old);
            slots->u1.Function = (DWORD)(uintptr_t)hook;
            VirtualProtect(&slots->u1.Function, 4, old, &old);
            logf("patched %s!%s in exe IAT", dll, func);
        }
    }
}

// ---------------------------------------------------------------- GDI presentation + exceptions
#include "../common/inline_hook.h"
static void* t_StretchDIBits;
static void* t_SetDIBitsToDevice;
static void* t_BitBlt;
static void* t_StretchBlt;
static long g_gdiLogged;

static std::string DcInfo(HDC dc)
{
    char b[96];
    HWND w = WindowFromDC(dc);
    HBITMAP bmp = (HBITMAP)GetCurrentObject(dc, OBJ_BITMAP);
    BITMAP bm = {};
    if (bmp) GetObject(bmp, sizeof(bm), &bm);
    sprintf_s(b, "dc=%p wnd=%p bmp=%ldx%ldx%d", dc, w, bm.bmWidth, bm.bmHeight, bm.bmBitsPixel);
    return b;
}

static bool GdiDetail()
{
    return g_gdiLogged++ < 60 || DetailFrame();
}

static int WINAPI Hook_StretchDIBits(HDC dc, int xd, int yd, int wd, int hd, int xs, int ys, int ws, int hs, const void* bits, const BITMAPINFO* bi, UINT usage, DWORD rop)
{
    g_counts["GDI::StretchDIBits"]++;
    if (GdiDetail())
        logf("  StretchDIBits %s dst(%d,%d %dx%d) src(%d,%d %dx%d) dib %ldx%ld %dbpp rop=%lx", DcInfo(dc).c_str(), xd, yd, wd, hd, xs, ys, ws, hs,
             bi ? bi->bmiHeader.biWidth : 0, bi ? bi->bmiHeader.biHeight : 0, bi ? bi->bmiHeader.biBitCount : 0, rop);
    if (WindowFromDC(dc)) EndFrame("StretchDIBits to window");
    return ((int(WINAPI*)(HDC, int, int, int, int, int, int, int, int, const void*, const BITMAPINFO*, UINT, DWORD))t_StretchDIBits)(dc, xd, yd, wd, hd, xs, ys, ws, hs, bits, bi, usage, rop);
}

static int WINAPI Hook_SetDIBitsToDevice(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const void* bits, const BITMAPINFO* bi, UINT usage)
{
    g_counts["GDI::SetDIBitsToDevice"]++;
    if (GdiDetail())
        logf("  SetDIBitsToDevice %s dst(%d,%d %lux%lu) src(%d,%d) lines %u+%u dib %ldx%ld %dbpp", DcInfo(dc).c_str(), xd, yd, w, h, xs, ys, start, lines,
             bi ? bi->bmiHeader.biWidth : 0, bi ? bi->bmiHeader.biHeight : 0, bi ? bi->bmiHeader.biBitCount : 0);
    if (WindowFromDC(dc)) EndFrame("SetDIBitsToDevice to window");
    return ((int(WINAPI*)(HDC, int, int, DWORD, DWORD, int, int, UINT, UINT, const void*, const BITMAPINFO*, UINT))t_SetDIBitsToDevice)(dc, xd, yd, w, h, xs, ys, start, lines, bits, bi, usage);
}

static BOOL WINAPI Hook_BitBlt(HDC dst, int x, int y, int w, int h, HDC src, int xs, int ys, DWORD rop)
{
    g_counts["GDI::BitBlt"]++;
    if (GdiDetail())
        logf("  BitBlt dst[%s] (%d,%d %dx%d) <- src[%s] (%d,%d) rop=%lx", DcInfo(dst).c_str(), x, y, w, h, src ? DcInfo(src).c_str() : "-", xs, ys, rop);
    if (WindowFromDC(dst)) EndFrame("BitBlt to window");
    return ((BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, DWORD))t_BitBlt)(dst, x, y, w, h, src, xs, ys, rop);
}

static BOOL WINAPI Hook_StretchBlt(HDC dst, int x, int y, int w, int h, HDC src, int xs, int ys, int ws, int hs, DWORD rop)
{
    g_counts["GDI::StretchBlt"]++;
    if (GdiDetail())
        logf("  StretchBlt dst[%s] (%d,%d %dx%d) <- src[%s] (%d,%d %dx%d) rop=%lx", DcInfo(dst).c_str(), x, y, w, h, src ? DcInfo(src).c_str() : "-", xs, ys, ws, hs, rop);
    if (WindowFromDC(dst)) EndFrame("StretchBlt to window");
    return ((BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD))t_StretchBlt)(dst, x, y, w, h, src, xs, ys, ws, hs, rop);
}

static LONG CALLBACK Veh(EXCEPTION_POINTERS* ep)
{
    static long n;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == 0x406D1388 || code == DBG_PRINTEXCEPTION_C || code == 0xE06D7363) return EXCEPTION_CONTINUE_SEARCH;
    if (n++ < 40) {
        HMODULE m = nullptr;
        char mod[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &m);
        if (m) GetModuleFileNameA(m, mod, MAX_PATH);
        logf("EXCEPTION %08lx at %p (%s+%lx) eip=%08lx", code, ep->ExceptionRecord->ExceptionAddress, strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod,
             m ? (DWORD)((uint8_t*)ep->ExceptionRecord->ExceptionAddress - (uint8_t*)m) : 0, ep->ContextRecord->Eip);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void InstallGdiHooks()
{
    t_StretchDIBits = inline_hook::Install(L"gdi32.dll", "StretchDIBits", (void*)Hook_StretchDIBits);
    t_SetDIBitsToDevice = inline_hook::Install(L"gdi32.dll", "SetDIBitsToDevice", (void*)Hook_SetDIBitsToDevice);
    t_BitBlt = inline_hook::Install(L"gdi32.dll", "BitBlt", (void*)Hook_BitBlt);
    t_StretchBlt = inline_hook::Install(L"gdi32.dll", "StretchBlt", (void*)Hook_StretchBlt);
    logf("GDI hooks: StretchDIBits=%d SetDIBitsToDevice=%d BitBlt=%d StretchBlt=%d", !!t_StretchDIBits, !!t_SetDIBitsToDevice, !!t_BitBlt, !!t_StretchBlt);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        InitializeCriticalSection(&g_cs);
        g_t0 = GetTickCount();
        g_origFlat = (void**)VirtualAlloc(nullptr, 64 * 64 * sizeof(void*), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        char path[MAX_PATH];
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        *(strrchr(path, '\\') + 1) = 0;
        strcat_s(path, "ddtrace.log");
        fopen_s(&g_log, path, "w");
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        logf("ddtrace loaded into %s", path);
        redirect::g_onRedirect = [](LPCWSTR n) { logf("redirected LoadLibrary(%ls)", n); };
        logf("LoadLibraryExW hook %s", redirect::Install(inst) ? "installed" : "FAILED");
        InstallGdiHooks();
        AddVectoredExceptionHandler(1, Veh);
        // Patching the exe's IAT trips the SecuROM loader. Not needed anyway:
        // with the winmm proxy the game resolves our exports directly.
        if (GetEnvironmentVariableA("DDTRACE_IAT", nullptr, 0)) {
            HMODULE exe = GetModuleHandleA(nullptr);
            PatchIAT(exe, "kernel32.dll", "GetProcAddress", (void*)Hook_GetProcAddress);
            PatchIAT(exe, "kernel32.dll", "LoadLibraryA", (void*)Hook_LoadLibraryA);
        }
    } else if (reason == DLL_PROCESS_DETACH && g_log) {
        logf("unload after %ld frames", g_frame);
        fclose(g_log);
        g_log = nullptr;
    }
    return TRUE;
}

// ---------------------------------------------------------------- remaining exports
#include "../common/passthrough.h"
PASSTHROUGH_EXPORT(AcquireDDThreadLock)
PASSTHROUGH_EXPORT(CompleteCreateSysmemSurface)
PASSTHROUGH_EXPORT(D3DParseUnknownCommand)
PASSTHROUGH_EXPORT(DDGetAttachedSurfaceLcl)
PASSTHROUGH_EXPORT(DDInternalLock)
PASSTHROUGH_EXPORT(DDInternalUnlock)
PASSTHROUGH_EXPORT(DSoundHelp)
PASSTHROUGH_EXPORT(DirectDrawEnumerateExW)
PASSTHROUGH_EXPORT(DirectDrawEnumerateW)
PASSTHROUGH_EXPORT(DllCanUnloadNow)
PASSTHROUGH_EXPORT(GetDDSurfaceLocal)
PASSTHROUGH_EXPORT(GetOLEThunkData)
PASSTHROUGH_EXPORT(GetSurfaceFromDC)
PASSTHROUGH_EXPORT(RegisterSpecialCase)
PASSTHROUGH_EXPORT(ReleaseDDThreadLock)
PASSTHROUGH_EXPORT(SetAppCompatData)
