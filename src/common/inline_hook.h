// Minimal x86 inline hook for Windows system functions that start with the
// standard hot-patchable prologue "mov edi,edi / push ebp / mov ebp,esp".
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>

namespace inline_hook {

// Hooks `fn` so it jumps to `hook`. Returns a trampoline that calls the
// original function, or nullptr if the prologue is not the expected one.
inline void* Install(void* fn, void* hook)
{
    static const uint8_t prologue[5] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
    uint8_t* p = (uint8_t*)fn;
    if (!p || memcmp(p, prologue, 5) != 0) return nullptr;
    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(tr, prologue, 5);
    tr[5] = 0xE9;
    *(int32_t*)(tr + 6) = (int32_t)((p + 5) - (tr + 10));
    DWORD old;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)((uint8_t*)hook - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return tr;
}

// Functions that are only "jmp [slot]" stubs (e.g. user32!SetCursorPos ->
// win32u): retarget the slot. The original receives the identical stack.
inline void* InstallIndirect(void* fn, void* hook)
{
    uint8_t* p = (uint8_t*)fn;
    if (!p || p[0] != 0xFF || p[1] != 0x25) return nullptr;
    void** slot = *(void***)(p + 2);
    void* orig = *slot;
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return orig;
}

inline void* Install(const wchar_t* module, const char* name, void* hook)
{
    HMODULE m = GetModuleHandleW(module);
    if (!m) m = LoadLibraryW(module);
    if (!m) return nullptr;
    void* fn = (void*)GetProcAddress(m, name);
    void* tr = Install(fn, hook);
    return tr ? tr : InstallIndirect(fn, hook);
}

} // namespace inline_hook
