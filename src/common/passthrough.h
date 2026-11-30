// Forwarding stubs for the ddraw.dll exports a replacement does not implement
// itself. Each stub jumps to the same export of the real system ddraw.dll.
// The .def file must give every export the ordinal it has in the system DLL:
// the games import ddraw functions by ordinal (DirectDrawCreate = 8).
#pragma once
#include <windows.h>
#include "redirect.h"

namespace passthrough {

inline HMODULE System()
{
    static HMODULE h = redirect::LoadSystemDDraw();
    return h;
}

inline FARPROC Resolve(const char* name)
{
    return GetProcAddress(System(), name);
}

} // namespace passthrough

#define PASSTHROUGH_EXPORT(name)                                          \
    extern "C" __declspec(naked) void Pass_##name()                       \
    {                                                                     \
        static FARPROC fn;                                                \
        __asm { mov eax, fn }                                             \
        __asm { test eax, eax }                                           \
        __asm { jnz go }                                                  \
        __asm { pushad }                                                  \
        fn = passthrough::Resolve(#name);                                 \
        __asm { popad }                                                   \
        __asm { mov eax, fn }                                             \
        __asm { go: jmp eax }                                             \
    }
