#pragma once
// Host fibers for the guest scheduler (one per OSThread). Windows fibers here; a Linux/mobile port
// adds its backend (ucontext / boost.context) behind the same four calls.
#include <cstddef>

namespace fiber
{
    using Entry = void (*)(void*);
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace fiber
{
    inline void* FromThread() { return ConvertThreadToFiber(nullptr); }
    inline void* Create(size_t stack, Entry entry, void* arg) { return CreateFiber(stack, (LPFIBER_START_ROUTINE)entry, arg); }
    inline void Switch(void* f) { SwitchToFiber(f); }
    inline void Delete(void* f) { DeleteFiber(f); }
}
#else
#error "fiber.h: no fiber backend for this platform yet"
#endif
