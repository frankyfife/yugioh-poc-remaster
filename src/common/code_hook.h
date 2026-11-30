// Detour for functions inside the game exe. The caller states how many
// prologue bytes to relocate; they must be whole instructions without
// relative branches (checked by hand per game build and documented at the
// call site). `expect` guards against running on a different exe build.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>

namespace code_hook {

inline void* Install(uint32_t addr, void* hook, const uint8_t* expect, int len)
{
    uint8_t* p = (uint8_t*)(uintptr_t)addr;
    if (len < 5 || memcmp(p, expect, len) != 0) return nullptr;
    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(tr, p, len);
    tr[len] = 0xE9;
    *(int32_t*)(tr + len + 1) = (int32_t)((p + len) - (tr + len + 5));
    DWORD old;
    VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)((uint8_t*)hook - (p + 5));
    for (int i = 5; i < len; i++) p[i] = 0x90;
    VirtualProtect(p, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return tr;
}

// Observer: calls `cb(stack)` before the original function runs, with the
// stack untouched (stack[0] = return address, stack[1..] = arguments; ecx
// etc. are preserved). Works for any calling convention and for prologues
// that address the stack. `relCallAt` is the offset of an E8 rel32 call
// inside the relocated bytes (or -1); its target is kept. Returns false if
// the prologue does not match.
typedef void(__cdecl* ObserverFn)(uint32_t* stack, uint32_t ecx);

inline bool Observe(uint32_t addr, ObserverFn cb, const uint8_t* expect, int len, int relCallAt = -1)
{
    uint8_t* p = (uint8_t*)(uintptr_t)addr;
    if (len < 5 || memcmp(p, expect, len) != 0) return false;
    uint8_t* s = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    uint8_t* q = s;
    *q++ = 0x60;                                            // pushad
    *q++ = 0x51;                                            // push ecx
    *q++ = 0x8D; *q++ = 0x44; *q++ = 0x24; *q++ = 0x24;     // lea eax, [esp+36]
    *q++ = 0x50;                                            // push eax
    *q++ = 0xB8; *(uint32_t*)q = (uint32_t)(uintptr_t)cb; q += 4; // mov eax, cb
    *q++ = 0xFF; *q++ = 0xD0;                               // call eax
    *q++ = 0x83; *q++ = 0xC4; *q++ = 0x08;                  // add esp, 8
    *q++ = 0x61;                                            // popad
    memcpy(q, p, len);                                      // relocated prologue
    if (relCallAt >= 0 && relCallAt + 5 <= len && q[relCallAt] == 0xE8)
        *(int32_t*)(q + relCallAt + 1) += (int32_t)(p - q);
    q += len;
    *q = 0xE9; *(int32_t*)(q + 1) = (int32_t)((p + len) - (q + 5)); // jmp back
    DWORD old;
    VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)(s - (p + 5));
    for (int i = 5; i < len; i++) p[i] = 0x90;
    VirtualProtect(p, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return true;
}

} // namespace code_hook
