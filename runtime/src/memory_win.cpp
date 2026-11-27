// Guest memory map on Windows: placeholder reservation, MEM1/MEM2 as file mappings viewed twice
// (cached + uncached mirror), other regions committed. Untouched space stays reserved, so stray
// guest accesses fault instead of silently reading zeros.
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include "memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#pragma comment(lib, "onecore.lib") // VirtualAlloc2 / MapViewOfFile3

namespace mem
{
    uint8_t* base = nullptr;

    static bool SplitPlaceholder(uint32_t guest, uint32_t size)
    {
        if (!VirtualFree(base + guest, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        {
            std::fprintf(stderr, "mem: split %08X+%X failed (%lu)\n", guest, size, GetLastError());
            return false;
        }
        return true;
    }

    static bool MapShared(HANDLE section, uint32_t guest, uint32_t size)
    {
        if (!SplitPlaceholder(guest, size))
            return false;
        void* p = MapViewOfFile3(section, GetCurrentProcess(), base + guest, 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (p != base + guest)
        {
            std::fprintf(stderr, "mem: map %08X+%X failed (%lu)\n", guest, size, GetLastError());
            return false;
        }
        return true;
    }

    static bool Commit(uint32_t guest, uint32_t size)
    {
        if (!SplitPlaceholder(guest, size))
            return false;
        void* p = VirtualAlloc2(GetCurrentProcess(), base + guest, size, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (p != base + guest)
        {
            std::fprintf(stderr, "mem: commit %08X+%X failed (%lu)\n", guest, size, GetLastError());
            return false;
        }
        return true;
    }

    static bool MirroredRam(uint32_t cached, uint32_t uncached, uint32_t size)
    {
        HANDLE section = CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, FILE_MAP_ALL_ACCESS, PAGE_READWRITE, SEC_COMMIT, size, nullptr, nullptr, 0);
        if (!section)
            return false;
        bool ok = MapShared(section, cached, size) && MapShared(section, uncached, size);
        CloseHandle(section); // views keep it alive
        return ok;
    }

    bool Init(uint32_t funcTableSize)
    {
        base = (uint8_t*)VirtualAlloc2(GetCurrentProcess(), nullptr, 0x100000000ull, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (!base)
            return false;

        funcTableSize = (funcTableSize + 0xFFFF) & ~0xFFFFu;
        bool ok = MirroredRam(MEM1_BASE, MEM1_MIRROR, MEM1_SIZE)
            && MirroredRam(MEM2_BASE, MEM2_MIRROR, MEM2_SIZE)
            && Commit(HOMES_BASE, HOMES_SIZE)
            && Commit(FUNC_TABLE_BASE, funcTableSize)
            && Commit(LOCKED_CACHE, LOCKED_CACHE_SIZE)
            && Commit(SCRATCH_BASE, SCRATCH_SIZE)
            // Hardware register window as plain RAM: SDK code that is not HLE'd reads 0 instead of
            // faulting. Real behaviour lives in the HLE layer (VI/DVD/IOS/AX/SI by function name).
            // The whole 0xCC000000-0xCDFFFFFF window: on console a stray uncached pointer there does
            // not fault either (P+ hooks dereference 0xCCCCCCCC, the MEM1 arena fill, before their
            // module loads).
            && Commit(0xCC000000, 0x02000000)
            && Commit(0, LOW_ZERO_SIZE);
        DWORD old;
        ok = ok && VirtualProtect(base, LOW_ZERO_SIZE, PAGE_NOACCESS, &old);
        // The write-gather pipe (0xCC008000) must only be reached through the recompiler's
        // PpcWgpipeWrite* routing; a store that slips past it would silently drop GX bytes.
        // Read-only makes it fault, and the crash handler names the generated code line.
        return ok && Protect(0xCC008000, 0x1000, false);
    }

    bool LowZeroRead(uintptr_t hostAddr)
    {
        static const bool off = std::getenv("PM_LOW_READ_FAULT") != nullptr;
        if (off || !base || hostAddr < uintptr_t(base) || hostAddr >= uintptr_t(base) + LOW_ZERO_SIZE)
            return false;
        DWORD old;
        return VirtualProtect((void*)(hostAddr & ~uintptr_t(0xFFF)), 0x1000, PAGE_READONLY, &old) != 0;
    }

    bool Protect(uint32_t guest, uint32_t size, bool writable)
    {
        DWORD old;
        return VirtualProtect(base + guest, size, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
    }
}
