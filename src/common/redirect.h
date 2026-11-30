// Redirects every LoadLibrary of "ddraw.dll" (any path) to this module.
//
// The Power of Chaos games load the system ddraw.dll by full path from code
// that SecuROM unpacks at runtime, so neither the app-local DLL search nor
// IAT patching reaches them. We inline-hook kernelbase!LoadLibraryExW (every
// LoadLibrary* variant ends there) using its standard
// "mov edi,edi / push ebp / mov ebp,esp" prologue.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <wchar.h>

namespace redirect {

typedef HMODULE(WINAPI* PFN_LLEXW)(LPCWSTR, HANDLE, DWORD);
inline HMODULE g_self;
inline PFN_LLEXW g_tramp;     // calls the original LoadLibraryExW
inline void (*g_onRedirect)(LPCWSTR);

inline bool IsDDrawPath(LPCWSTR name)
{
    if (!name) return false;
    const wchar_t* base = wcsrchr(name, L'\\');
    const wchar_t* base2 = wcsrchr(name, L'/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : name;
    return !_wcsicmp(base, L"ddraw.dll") || !_wcsicmp(base, L"ddraw");
}

inline HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    if (IsDDrawPath(name) && !(flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE))) {
        if (g_onRedirect) g_onRedirect(name);
        // Keep the reference count balanced with the game's FreeLibrary.
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(g_self, self, MAX_PATH);
        return g_tramp(self, file, flags);
    }
    return g_tramp(name, file, flags);
}

// Loads the real system ddraw.dll, bypassing the redirect.
inline HMODULE LoadSystemDDraw()
{
    wchar_t p[MAX_PATH];
    GetSystemDirectoryW(p, MAX_PATH);
    wcscat_s(p, L"\\ddraw.dll");
    return g_tramp ? g_tramp(p, nullptr, 0) : LoadLibraryW(p);
}

inline bool Install(HMODULE self)
{
    g_self = self;
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    uint8_t* fn = kb ? (uint8_t*)GetProcAddress(kb, "LoadLibraryExW") : nullptr;
    if (!fn) fn = (uint8_t*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryExW");
    static const uint8_t prologue[5] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
    if (!fn || memcmp(fn, prologue, 5) != 0) return false;

    // Trampoline: original 5 bytes + jmp back behind them.
    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(tr, prologue, 5);
    tr[5] = 0xE9;
    *(int32_t*)(tr + 6) = (int32_t)((fn + 5) - (tr + 10));
    g_tramp = (PFN_LLEXW)tr;

    DWORD old;
    VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    *(int32_t*)(fn + 1) = (int32_t)((uint8_t*)Hook_LoadLibraryExW - (fn + 5));
    VirtualProtect(fn, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    return true;
}

} // namespace redirect
